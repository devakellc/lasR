#include "EPTio.h"
#include "Header.h"
#include "LASio.h"
#include "Shape.h"
#include "error.h"
#include "print.h"

#include <nlohmann/json.hpp>

#ifdef USING_GDAL
#include <cpl_error.h>
#include <cpl_vsi.h>
#include <cpl_multiproc.h>
#endif

#include <fstream>
#include <functional>
#include <future>
#include <sstream>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <cmath>
#include <thread>
#include <utility>
#include <vector>

// Detect remote schemes regardless of GDAL availability so callers can produce
// a clear "requires GDAL" error rather than letting an HTTPS URL fall through
// to ifstream as if it were a local path.
static bool is_remote(const std::string& path)
{
  if (path.compare(0, 7, "http://") == 0) return true;
  if (path.compare(0, 8, "https://") == 0) return true;
  if (path.compare(0, 9, "/vsicurl/") == 0) return true;
  if (path.compare(0, 7, "/vsis3/") == 0) return true;
  if (path.compare(0, 7, "/vsigs/") == 0) return true;
  if (path.compare(0, 7, "/vsiaz/") == 0) return true;
  if (path.compare(0, 9, "/vsiadls/") == 0) return true;
  if (path.compare(0, 8, "/vsioss/") == 0) return true;
  if (path.compare(0, 10, "/vsiswift/") == 0) return true;
  return false;
}

// The query string of a signed URL is a credential (?token=..., ?X-Amz-Signature=...): a path
// goes into a message, or into an exception that becomes one, without it.
static std::string without_query(const std::string& path)
{
  return path.substr(0, path.find('?'));
}

// GDAL words its own errors and may quote the URL it was given
static std::string without_secret(std::string text, const std::string& secret)
{
  if (secret.empty()) return text;
  for (size_t pos = text.find(secret) ; pos != std::string::npos ; pos = text.find(secret, pos))
    text.erase(pos, secret.size());
  return text;
}

namespace {

// Keeps what GDAL has to say on this thread out of stderr while it is alive: an error is returned
// to the caller, who words it without the query string of the URL. Only GDAL's own debug output
// (CPL_DEBUG) still goes through.
struct QuietGdalErrors
{
  QuietGdalErrors()
  {
#ifdef USING_GDAL
    CPLPushErrorHandler(CPLQuietErrorHandler);
#endif
  }
  ~QuietGdalErrors()
  {
#ifdef USING_GDAL
    CPLPopErrorHandler();
#endif
  }
  QuietGdalErrors(const QuietGdalErrors&) = delete;
  QuietGdalErrors& operator=(const QuietGdalErrors&) = delete;
};

// Declared first in the body of a worker thread, it frees the thread's GDAL
// thread-local state when the thread ends. On Windows, GDAL keeps per-thread
// state (the /vsicurl/ connection cache with its curl multi handle and
// sockets) in Win32 TLS, which has no thread-exit destructor: GDAL's DllMain
// cleanup is MSVC-only, and Rtools links GDAL statically. Without this every
// worker would leak that state. GDAL's own thread wrapper calls
// CPLCleanupTLS() after the thread body in the same way. On POSIX the TLS key
// destructor would free the state at thread exit anyway, so freeing it a
// moment earlier changes nothing.
// CPLCleanupTLS() on POSIX reads GDAL's TLS key without checking that it was
// created. In lasR it always exists by then (the FileCollection's CRS has used
// GDAL), but calling CPLGetTLS() first makes the guard safe on its own.
struct WorkerThreadGdalCleanup
{
  WorkerThreadGdalCleanup() = default;
  WorkerThreadGdalCleanup(const WorkerThreadGdalCleanup&) = delete;
  WorkerThreadGdalCleanup& operator=(const WorkerThreadGdalCleanup&) = delete;
  ~WorkerThreadGdalCleanup()
  {
#ifdef USING_GDAL
    CPLGetTLS(CTLS_ERRORCONTEXT);
    CPLCleanupTLS();
#endif
  }
};

}  // namespace

// A few threads that run the jobs they are given, in the order they were given, and stay alive
// between two jobs. GDAL keeps the /vsicurl/ connections of a thread for as long as the thread
// lives: with a thread per request (std::async) every tile and every hierarchy page paid a new
// TCP and TLS handshake, here a connection serves all the requests of its thread.
//
// A job runs GDAL's file API and standard C++ only. It never prints and never reaches lasR's
// message queue or R: what it has to report goes back in its result. What it throws is stored in
// its future and rethrown by get().
class EPTio::WorkerPool
{
public:
  explicit WorkerPool(size_t max_threads) : max_threads(max_threads < 1 ? 1 : max_threads)
  {
    threads.reserve(this->max_threads);
  }

  // Waits for the job each thread is running. The jobs still queued are dropped: nobody is left
  // to read their result (a future of theirs would report a broken promise).
  ~WorkerPool()
  {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stopping = true;
    }
    wakeup.notify_all();
    for (auto& thread : threads) thread.join();
  }

  WorkerPool(const WorkerPool&) = delete;
  WorkerPool& operator=(const WorkerPool&) = delete;

  // Queues a job and returns the future of its result. A thread is started only when every one
  // already started is busy. Throws, and queues nothing, when the job would have no thread at all
  // to run it (the system refuses a new thread, std::system_error) or cannot be allocated.
  template <typename Job>
  auto submit(Job job) -> std::future<decltype(job())>
  {
    typedef decltype(job()) Result;
    auto task = std::make_shared<std::packaged_task<Result()>>(std::move(job));
    std::future<Result> result = task->get_future();

    {
      std::lock_guard<std::mutex> lock(mutex);
      if (jobs.size() >= idle && threads.size() < max_threads)
      {
        try { threads.emplace_back([this] { run(); }); }
        catch (const std::system_error&) { if (threads.empty()) throw; }
      }
      jobs.push_back([task] { (*task)(); });
    }

    wakeup.notify_one();
    return result;
  }

  size_t threads_started() const
  {
    std::lock_guard<std::mutex> lock(mutex);
    return threads.size();
  }

private:
  void run()
  {
    WorkerThreadGdalCleanup gdal_cleanup;
    QuietGdalErrors quiet;

    std::unique_lock<std::mutex> lock(mutex);
    for (;;)
    {
      idle++;
      wakeup.wait(lock, [this] { return stopping || !jobs.empty(); });
      idle--;
      if (stopping) return;

      std::function<void()> job = std::move(jobs.front());
      jobs.pop_front();

      lock.unlock();
      job(); // a packaged_task: it does not throw, its future does
      job = nullptr; // releases the task, and so a promise nobody waits for, outside the lock
      lock.lock();
    }
  }

  const size_t max_threads;
  mutable std::mutex mutex;
  std::condition_variable wakeup;
  std::deque<std::function<void()>> jobs;
  std::vector<std::thread> threads;
  size_t idle = 0;
  bool stopping = false;
};

EPTio::EPTio()
{
  remote = false;
  opened = false;
  srs_epsg = 0;
  depth_limit = -1;
  total_points = 0;
  current_tile = nullptr;
  points_read = 0;
  aoi_buffer = 0;

  // Prefetch depth. Default 4 saturates AWS S3 from a single EPTio (matches
  // PDAL's readers.ept requests=15 default, capped at 4 since that's the
  // measured plateau). Env override LASR_EPT_PREFETCH clamps to [1, 32].
  prefetch_depth = 4;
  if (const char* env = std::getenv("LASR_EPT_PREFETCH"))
  {
    try {
      int v = std::stoi(env);
      if (v >= 1 && v <= 32) prefetch_depth = v;
    } catch (...) { /* keep default on garbage */ }
  }

  for (int i = 0; i < 6; i++)
  {
    cube_bounds[i] = 0;
    conf_bounds[i] = 0;
  }
}

EPTio::~EPTio()
{
  close();
}

void EPTio::open(const std::string& endpoint)
{
  if (opened)
    throw std::logic_error("Internal error: EPTio already opened");

  // Short-circuit: use metadata from index if available
  if (index) {
    this->remote = index->remote;
    this->base_path = index->base_path;
    this->query_string = index->query_string;
    this->ept_metadata = index->ept_metadata;
    for (int i = 0; i < 6; ++i) {
      cube_bounds[i] = index->cube_bounds[i];
      conf_bounds[i] = index->conf_bounds[i];
    }
    this->srs_wkt = index->srs_wkt;
    this->srs_epsg = index->srs_epsg;
    this->probe_tile_path = index->probe_tile_path;
    opened = true;
    return;
  }

  // Determine if remote
  this->remote = is_remote(endpoint);

  // Separate query string from path (for signed URLs like ?token=...)
  std::string clean_endpoint = endpoint;
  size_t qpos = endpoint.find('?');
  if (qpos != std::string::npos)
  {
    query_string = endpoint.substr(qpos);
    clean_endpoint = endpoint.substr(0, qpos);
  }

  // Derive base_path by stripping ept.json
  base_path = clean_endpoint;
  size_t pos = base_path.rfind("ept.json");
  if (pos != std::string::npos)
    base_path = base_path.substr(0, pos);
  else
    throw std::runtime_error("EPT endpoint must point to an ept.json file: " + without_query(endpoint));

  // Ensure trailing slash
  if (!base_path.empty() && base_path.back() != '/')
    base_path += '/';

  parse_ept_json();
  opened = true;
  find_probe_tile();
}

void EPTio::find_probe_tile()
{
  // Walk the hierarchy (BFS) until we find a real tile, and record its path
  // for later use by populate_header(). Descend into sub-hierarchy pages
  // (point_count == -1) as needed so sparse/deep hierarchies still yield a
  // usable result. Fail loudly rather than leave probe_tile_path empty.
  //
  // A tile the hierarchy lists but that cannot be opened is an error, raised
  // with its own message: the other tiles are read the same way and would fail
  // the same way, and trying them meant fetching every page of the hierarchy of
  // a remote dataset, without a word, before failing anyway.
  std::deque<EPTkey> pages_to_visit;
  pages_to_visit.push_back(EPTkey(0, 0, 0, 0));
  std::string page_error;

  while (!pages_to_visit.empty())
  {
    EPTkey page_key = pages_to_visit.front();
    pages_to_visit.pop_front();

    std::string hier_path = hierarchy_path(page_key);
    std::string json_str;
    try { json_str = read_file_contents(hier_path); }
    catch (const std::exception& e)
    {
      if (page_error.empty()) page_error = std::string(": ") + without_secret(e.what(), query_string);
      continue;
    }

    nlohmann::json hierarchy = nlohmann::json::parse(json_str);

    // First pass: try to open any leaf tile in this page
    for (auto& [key_str, value] : hierarchy.items())
    {
      int point_count = value.get<int>();
      if (point_count <= 0) continue;

      int d, x, y, z;
      if (sscanf(key_str.c_str(), "%d-%d-%d-%d", &d, &x, &y, &z) != 4)
        continue;

      EPTkey key(d, x, y, z);
      std::string path = tile_path(key);

      try
      {
        LASio probe;
        probe.open(path);
        probe.close();
        probe_tile_path = path;
        return;
      }
      catch (const std::exception& e)
      {
        // The message names the file as it was opened, query string included
        throw std::runtime_error("cannot read the tile " + without_query(path) + " of the EPT dataset " + base_path + ": " + without_secret(e.what(), query_string));
      }
    }

    // Second pass: queue any sub-hierarchy pages for further traversal
    for (auto& [key_str, value] : hierarchy.items())
    {
      if (value.get<int>() != -1) continue;
      int d, x, y, z;
      if (sscanf(key_str.c_str(), "%d-%d-%d-%d", &d, &x, &y, &z) != 4)
        continue;
      pages_to_visit.push_back(EPTkey(d, x, y, z));
    }
  }

  throw std::runtime_error("EPT dataset has no readable tiles to derive schema from: " + base_path + page_error);
}

void EPTio::parse_ept_json()
{
  // query_string is appended for signed URL authentication
  std::string json_str = read_file_contents(base_path + "ept.json" + query_string);
  ept_metadata = nlohmann::json::parse(json_str);

  // Validate dataType
  std::string data_type = ept_metadata.value("dataType", "");
  if (data_type != "laszip")
    throw std::runtime_error("EPT dataset uses '" + data_type + "' format, only 'laszip' is supported");

  // Read bounds (octree cube bounds)
  auto bounds = ept_metadata["bounds"];
  if (!bounds.is_array() || bounds.size() != 6)
    throw std::runtime_error("Invalid EPT bounds in ept.json");

  for (int i = 0; i < 6; i++)
    cube_bounds[i] = bounds[i].get<double>();

  // Read conforming bounds if available, otherwise use cube bounds
  if (ept_metadata.contains("boundsConforming"))
  {
    auto cbounds = ept_metadata["boundsConforming"];
    if (cbounds.is_array() && cbounds.size() == 6)
    {
      for (int i = 0; i < 6; i++)
        conf_bounds[i] = cbounds[i].get<double>();
    }
    else
    {
      for (int i = 0; i < 6; i++)
        conf_bounds[i] = cube_bounds[i];
    }
  }
  else
  {
    for (int i = 0; i < 6; i++)
      conf_bounds[i] = cube_bounds[i];
  }

  // Read SRS
  if (ept_metadata.contains("srs"))
  {
    auto srs = ept_metadata["srs"];
    srs_wkt = srs.value("wkt", "");
    std::string authority = srs.value("authority", "");
    std::string horizontal = srs.value("horizontal", "");
    if (srs_wkt.empty() && authority == "EPSG" && !horizontal.empty())
    {
      try { srs_epsg = std::stoi(horizontal); }
      catch (...) { srs_epsg = 0; }
    }
  }

  // Note: schema (attribute names, PDF, extra bytes, bit flags) is derived
  // from a real tile via LASio in populate_header(). Parsing the JSON schema
  // directly would miss naming variations, extra attributes, and LAS bit flags
  // that aren't exposed in ept.json.
}

void EPTio::populate_header(Header* header, bool)
{
  if (!opened)
    throw std::logic_error("Internal error: EPTio not opened");

  if (probe_tile_path.empty())
    throw std::logic_error("Internal error: no probe tile available to derive EPT schema");

  // Delegate schema construction (PDF, attributes, extra bytes, bit flags,
  // scale/offset) to LASio on a real tile. This avoids fragile guesses from
  // the EPT JSON schema, which uses inconsistent naming conventions across
  // datasets ("GpsTime"/"gpstime", "Red"/"red", "Infrared"/"NIR") and omits
  // LAS bit flags entirely.
  LASio probe;
  try
  {
    probe.open(probe_tile_path);
    probe.populate_header(header);
  }
  catch (const std::exception& e)
  {
    // The message names the file as it was opened, query string included
    throw std::runtime_error(without_secret(e.what(), query_string));
  }
  probe.close();

  // Override EPT-specific fields. The schema and scale/offset already came
  // from the probe tile.
  header->signature = "EPTF";

  // Use conforming bounds from ept.json (authoritative for the dataset,
  // not just the probe tile)
  header->min_x = conf_bounds[0];
  header->min_y = conf_bounds[1];
  header->min_z = conf_bounds[2];
  header->max_x = conf_bounds[3];
  header->max_y = conf_bounds[4];
  header->max_z = conf_bounds[5];

  // CRS from ept.json (overrides whatever LASio picked up from the tile VLRs)
  if (!srs_wkt.empty())
    header->set_crs(srs_wkt);
  else if (srs_epsg > 0)
    header->set_crs(srs_epsg);

  // Spatial index is always true for EPT (octree-indexed)
  header->spatial_index = true;

  // Point count from hierarchy traversal (populated during query)
  header->number_of_point_records = total_points;
}

void EPTio::query(const std::string& endpoint,
                  double xmin, double ymin, double xmax, double ymax,
                  double buffer, bool,
                  std::vector<std::string> filters)
{
  if (endpoint.empty())
    throw std::invalid_argument("EPT reader requires an endpoint path");

  // Reset depth limit so a previous query's setting doesn't carry over.
  depth_limit = -1;

  // Parse -depth from filters (injected as "-depth N" by the API)
  for (const auto& filter : filters)
  {
    size_t start = filter.find_first_not_of(" \t");
    std::string trimmed = (start == std::string::npos) ? "" : filter.substr(start);
    if (trimmed.compare(0, 7, "-depth ") == 0)
    {
      try { depth_limit = std::stoi(trimmed.substr(7)); }
      catch (...) { depth_limit = -1; }
    }
  }

  // Open the EPT endpoint
  if (!opened)
    open(endpoint);

  // Drain any in-flight prefetch from a prior query so it can't write
  // into the queues we are about to reset.
  cancel_prefetch();

  // Clear previous state
  tile_queue.clear();
  queried_nodes.clear();
  total_points = 0;
  points_read = 0;

  release_current_tile();

  // Traverse hierarchy with spatial filter (expand by buffer)
  aoi_buffer = buffer;
  double qxmin = xmin - buffer;
  double qymin = ymin - buffer;
  double qxmax = xmax + buffer;
  double qymax = ymax + buffer;

  traverse_hierarchy(qxmin, qymin, qxmax, qymax);

  // Sort tiles spatially for efficient reading. The order is total, down to the tiles stacked in
  // z: two tiles, hence two points, are read in the same order by every query that returns both,
  // the one of a whole endpoint and the one of a cell of it (FileCollection::partition_ept). A
  // stage that adds floats point after point gives the same sum on both
  std::sort(tile_queue.begin(), tile_queue.end(), [this](const EPTkey& a, const EPTkey& b) {
    double ax = (double)a.x / (1 << a.d);
    double bx = (double)b.x / (1 << b.d);
    if (ax < bx) return true;
    if (ax > bx) return false;
    double ay = (double)a.y / (1 << a.d);
    double by = (double)b.y / (1 << b.d);
    if (ay < by) return true;
    if (ay > by) return false;
    if (a.d != b.d) return a.d < b.d;
    return a.z < b.z;
  });
}

void EPTio::traverse_hierarchy(double qxmin, double qymin, double qxmax, double qymax)
{
  // The tiles the collection already walked (partition_ept) answer the query without reading the
  // hierarchy pages again. The same tests as load_hierarchy_page() select them.
  if (index && index->covers(qxmin, qymin, qxmax, qymax)) {
    for (const auto& t : index->tiles) {
      if (depth_limit >= 0 && t.key.d > depth_limit) continue;
      if (t.xmax < qxmin || t.xmin > qxmax || t.ymax < qymin || t.ymin > qymax) continue;
      if (aoi != nullptr && !aoi->intersects(t.xmin - aoi_buffer, t.ymin - aoi_buffer, t.xmax + aoi_buffer, t.ymax + aoi_buffer)) continue;
      tile_queue.push_back(t.key);
      total_points += t.point_count;
      queried_nodes.push_back({t.xmin, t.ymin, t.xmax, t.ymax, (size_t)t.point_count});
    }
    return;
  }
  EPTkey root(0, 0, 0, 0);
  load_hierarchy_page(root, qxmin, qymin, qxmax, qymax);
}

void EPTio::load_hierarchy_page(const EPTkey& page_key, double qxmin, double qymin, double qxmax, double qymax)
{
  std::string path = hierarchy_path(page_key);
  std::string json_str;
  bool is_root = (page_key.d == 0 && page_key.x == 0 && page_key.y == 0 && page_key.z == 0);

  try
  {
    json_str = read_file_contents(path);
  }
  catch (const std::exception& e)
  {
    if (is_root)
      throw std::runtime_error("Failed to read EPT hierarchy: " + without_query(path) + ": " + e.what());

    warning("EPT sub-hierarchy file not found: %s\n", without_query(path).c_str());
    return;
  }

  nlohmann::json hierarchy = nlohmann::json::parse(json_str);

  for (auto& [key_str, value] : hierarchy.items())
  {
    // Parse key "D-X-Y-Z"
    int d, x, y, z;
    if (sscanf(key_str.c_str(), "%d-%d-%d-%d", &d, &x, &y, &z) != 4)
      continue;

    EPTkey key(d, x, y, z);

    // Check depth limit
    if (depth_limit >= 0 && d > depth_limit)
      continue;

    // Compute node bounds and check intersection (2D)
    double nxmin, nymin, nzmin, nxmax, nymax, nzmax;
    compute_node_bounds(key, nxmin, nymin, nzmin, nxmax, nymax, nzmax);

    // 2D intersection test
    if (nxmax < qxmin || nxmin > qxmax || nymax < qymin || nymin > qymax)
      continue;

    // Growing the node rather than the polygon keeps the buffer without offsetting the geometry
    if (aoi != nullptr && !aoi->intersects(nxmin - aoi_buffer, nymin - aoi_buffer, nxmax + aoi_buffer, nymax + aoi_buffer))
      continue;

    int point_count = value.get<int>();

    if (point_count > 0)
    {
      // Node has points — add to queue
      tile_queue.push_back(key);
      total_points += point_count;
      queried_nodes.push_back({nxmin, nymin, nxmax, nymax, (size_t)point_count});
    }
    else if (point_count == -1)
    {
      // Sub-hierarchy exists — only recurse if deeper nodes are allowed
      if (depth_limit < 0 || d < depth_limit)
        load_hierarchy_page(key, qxmin, qymin, qxmax, qymax);
    }
    // point_count == 0: empty node, skip
  }
}

void EPTio::compute_node_bounds(const EPTkey& key,
                                double& nxmin, double& nymin, double& nzmin,
                                double& nxmax, double& nymax, double& nzmax) const
{
  double cube_size = cube_bounds[3] - cube_bounds[0]; // cube is isotropic
  double node_size = cube_size / (1 << key.d);

  nxmin = cube_bounds[0] + key.x * node_size;
  nymin = cube_bounds[1] + key.y * node_size;
  nzmin = cube_bounds[2] + key.z * node_size;
  nxmax = nxmin + node_size;
  nymax = nymin + node_size;
  nzmax = nzmin + node_size;
}

bool EPTio::read_point(Point* p)
{
  while (true)
  {
    // Try reading from current tile. LASlib throws when a tile cannot be decoded to its end (a
    // truncated or corrupt tile, a connection lost in the middle of it), with the name of the tile
    // in its message. The error ends the run: execute() abandons the chunk and raises the error on
    // the main thread. The old LASlib ended the tile there without a word, so the chunk silently
    // lacked the rest of the tile. A tile that cannot be opened at all is still skipped with a
    // warning, see open_next_tile().
    if (current_tile)
    {
      bool read = false;
      try
      {
        read = current_tile->read_point(p);
      }
      catch (const std::exception& e)
      {
        // A remote tile is decoded from its copy in /vsimem/: the error names the tile instead
        if (current_vsimem_path.empty()) throw;
        std::string what = e.what();
        for (size_t pos = what.find(current_vsimem_path) ; pos != std::string::npos ; pos = what.find(current_vsimem_path, pos + current_label.size()))
          what.replace(pos, current_vsimem_path.size(), current_label);
        throw std::runtime_error(what);
      }

      if (read)
      {
        points_read++;
        return true;
      }
    }

    // Current tile exhausted, try next
    if (!open_next_tile())
      return false;
  }
}

EPTio::TileFetch EPTio::fetch_tile(const std::string& url, const std::string& label,
                                   const std::string& vsimem_path, const std::string& secret)
{
  TileFetch fetched;
  fetched.label = label;

#ifdef USING_GDAL
  // Whatever goes wrong below, nothing is printed from here: see TileFetch
  QuietGdalErrors quiet;
  CPLErrorReset();

  auto failure = [&label, &secret](const std::string& what)
  {
    std::string message = what + " " + label;
    std::string detail = without_secret(CPLGetLastErrorMsg(), secret);
    if (!detail.empty()) message += ": " + detail;
    return message;
  };

  // The name is copied first: once the buffer is registered nothing below can throw, so a fetch
  // that fails or throws never leaves a /vsimem/ file behind
  fetched.vsimem_path = vsimem_path;

  // The whole tile is downloaded in one read, here, so that the thread that decodes the points
  // never waits for the network. An EPT tile is bounded by the span of the dataset, a few MB
  // compressed.
  std::unique_ptr<VSILFILE, int (*)(VSILFILE*)> src(VSIFOpenL(url.c_str(), "rb"), VSIFCloseL);
  if (!src)
  {
    fetched.vsimem_path.clear();
    fetched.failure = failure("Failed to open EPT tile");
    return fetched;
  }

  VSIFSeekL(src.get(), 0, SEEK_END);
  vsi_l_offset size = VSIFTellL(src.get());
  VSIFSeekL(src.get(), 0, SEEK_SET);

  if (size == 0 || static_cast<vsi_l_offset>(static_cast<size_t>(size)) != size)
  {
    fetched.vsimem_path.clear();
    fetched.failure = failure(size == 0 ? "Empty EPT tile, or tile of unknown size," : "EPT tile too large to be read in memory");
    return fetched;
  }

  // Read straight into the buffer /vsimem/ will own. VSIMalloc() returns NULL when the memory
  // cannot be had, where CPLMalloc() aborts the process.
  std::unique_ptr<GByte, void (*)(void*)> bytes(static_cast<GByte*>(VSIMalloc(static_cast<size_t>(size))), VSIFree);
  if (!bytes)
  {
    fetched.vsimem_path.clear();
    fetched.failure = "Out of memory reading EPT tile " + label + " (" + std::to_string(size) + " bytes)";
    return fetched;
  }

  size_t got = VSIFReadL(bytes.get(), 1, static_cast<size_t>(size), src.get());
  src.reset();
  if (got != static_cast<size_t>(size))
  {
    fetched.vsimem_path.clear();
    fetched.failure = failure("Short read (" + std::to_string(got) + " of " + std::to_string(size) + " bytes) on EPT tile");
    return fetched;
  }

  // VSIFileFromMemBuffer() makes the directory of the file when it is missing (before the first
  // tile of a process, or after something removed it) with a stat then a mkdir, which is not
  // atomic: of two threads staging at once, one finds the directory the other made in between, and
  // its registration fails. VSIMkdir() checks and creates under GDAL's lock: once it returns,
  // having made the directory or found it there (EEXIST), VSIFileFromMemBuffer() has nothing to
  // make. Done for every tile rather than once per process, so that nothing relies on the
  // directory staying. GDAL 3.8 to 3.12 have the race; 3.13 lets VSIFileFromMemBuffer() accept a
  // directory another thread made first, so this call can go once 3.13 is the oldest GDAL
  // supported. Its result is not an error to report: -1 with EEXIST is the usual case.
  CPL_IGNORE_RET_VAL(VSIMkdir(fetched.vsimem_path.substr(0, fetched.vsimem_path.rfind('/')).c_str(), 0755));

  // With bTakeOwnership = TRUE the file owns the buffer from here on: VSIUnlink() frees it
  VSILFILE* mem = VSIFileFromMemBuffer(fetched.vsimem_path.c_str(), bytes.get(), size, TRUE);
  if (mem == nullptr)
  {
    fetched.vsimem_path.clear();
    fetched.failure = failure("Failed to stage in memory EPT tile");
    return fetched;
  }
  bytes.release();
  VSIFCloseL(mem);
#else
  (void)url; (void)vsimem_path; (void)secret;
  fetched.failure = "Remote EPT endpoints require GDAL support: " + label;
#endif

  return fetched;
}

// The /vsimem/ file a remote tile is staged in. The process-wide counter alone makes the name
// unique among the readers of several endpoints and of several chunks read at once; the tile key
// is there for whoever lists /vsimem/.
static std::string staged_tile_name(int d, int x, int y, int z)
{
  static std::atomic<uint64_t> counter{0};
  uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
  char name[128];
  snprintf(name, sizeof(name), "/vsimem/lasR_ept/%llu_%d-%d-%d-%d.laz", static_cast<unsigned long long>(seq), d, x, y, z);
  return name;
}

// What GDAL opens for a tile or a hierarchy page of a remote endpoint
static std::string vsi_url(const std::string& path)
{
  return (path.compare(0, 4, "http") == 0) ? "/vsicurl/" + path : path;
}

void EPTio::prefetch_next_tile()
{
  // Only a remote tile is worth a thread: a local one is opened where it is read
  if (!remote) return;

  // Top up the queue to prefetch_depth. The pool throws when it has no thread to give the job
  // (the system refuses a new thread under heavy outer parallelism, std::system_error) or no
  // memory (std::bad_alloc). The key is then put back and open_next_tile() fetches the tile
  // itself.
  while ((int)prefetch_queue.size() < prefetch_depth && !tile_queue.empty())
  {
    EPTkey key = tile_queue.front();
    tile_queue.pop_front();
    try
    {
      if (!fetch_pool) fetch_pool.reset(new WorkerPool(prefetch_depth));

      // The job holds copies of what it needs and nothing of this reader
      std::string url = vsi_url(tile_path(key));
      std::string label = tile_label(key);
      std::string name = staged_tile_name(key.d, key.x, key.y, key.z);
      std::string secret = query_string;
      prefetch_queue.push_back(fetch_pool->submit([url, label, name, secret]() { return fetch_tile(url, label, name, secret); }));
    }
    catch (const std::exception&)
    {
      tile_queue.push_front(key);
      break;
    }
  }
}

void EPTio::cancel_prefetch() noexcept
{
  // A fetch cannot be interrupted: each one is waited for, then the file it staged is unlinked,
  // or it would stay in memory until the process ends. Reached from close() and the destructor,
  // so nothing may leave it: these tiles were given up, and so is what their fetch has to report
  // or to throw. Each future leaves the queue before it is asked for its result, so one that
  // throws is not asked twice.
  while (!prefetch_queue.empty())
  {
    std::future<TileFetch> fetch = std::move(prefetch_queue.front());
    prefetch_queue.pop_front();

    try
    {
      TileFetch abandoned = fetch.get();
#ifdef USING_GDAL
      if (!abandoned.vsimem_path.empty()) VSIUnlink(abandoned.vsimem_path.c_str());
#endif
    }
    catch (...)
    {
      // fetch_tile() stages nothing when it throws
    }
  }
}

void EPTio::release_current_tile() noexcept
{
  if (current_tile)
  {
    try { current_tile->close(); } catch (...) { }
    delete current_tile;
    current_tile = nullptr;
  }

#ifdef USING_GDAL
  // Closing the tile does not free the bytes it was read from
  if (!current_vsimem_path.empty()) VSIUnlink(current_vsimem_path.c_str());
#endif
  current_vsimem_path.clear();
  current_label.clear();
}

size_t EPTio::fetch_threads_started() const
{
  return fetch_pool ? fetch_pool->threads_started() : 0;
}

bool EPTio::open_next_tile()
{
  release_current_tile();

  for (;;)
  {
    // Keeps prefetch_depth remote tiles downloading while the one opened below is read
    prefetch_next_tile();

    std::string path;   // what LASio opens
    std::string label;  // what a message calls it

    if (!prefetch_queue.empty())
    {
      // The future leaves the queue before it is asked for its result. get() rethrows what the
      // fetch threw: the reader needs this tile, so its caller hears about it here, and finds
      // the queue in order if it reads on
      std::future<TileFetch> fetch = std::move(prefetch_queue.front());
      prefetch_queue.pop_front();
      TileFetch fetched = fetch.get();

      if (!fetched.failure.empty())
      {
        warning("%s\n", fetched.failure.c_str());
        continue;
      }

      // The staged file is the reader's from here on, before anything else can throw:
      // release_current_tile() unlinks it
      current_vsimem_path = std::move(fetched.vsimem_path);
      label = std::move(fetched.label);
      path = current_vsimem_path;
    }
    else if (!tile_queue.empty())
    {
      EPTkey key = tile_queue.front();
      tile_queue.pop_front();
      label = tile_label(key);

      if (remote)
      {
        // No thread could be given to this tile: it is fetched here
        TileFetch fetched = fetch_tile(vsi_url(tile_path(key)), label, staged_tile_name(key.d, key.x, key.y, key.z), query_string);
        if (!fetched.failure.empty())
        {
          warning("%s\n", fetched.failure.c_str());
          continue;
        }
        current_vsimem_path = std::move(fetched.vsimem_path);
        path = current_vsimem_path;
      }
      else
      {
        path = tile_path(key);
      }
    }
    else
    {
      return false;
    }

    // LASlib reads the tile on this thread, the one lasR reads the points on: what LASlib and
    // LASio have to say (a malformed VLR, a truncated file) goes through lasR's messages
    current_tile = new LASio();
    current_label = label;

    try
    {
      current_tile->open(path);
      // populate_header initializes LASlib's point reader and extrabytes accessors
      Header temp_header;
      current_tile->populate_header(&temp_header);
      return true;
    }
    catch (const std::exception& e)
    {
      release_current_tile();
      warning("Failed to open EPT tile %s: %s\n", label.c_str(), without_secret(e.what(), query_string).c_str());
    }
  }
}

std::string EPTio::tile_path(const EPTkey& key) const
{
  return base_path + "ept-data/" +
    std::to_string(key.d) + "-" +
    std::to_string(key.x) + "-" +
    std::to_string(key.y) + "-" +
    std::to_string(key.z) + ".laz" + query_string;
}

std::string EPTio::tile_label(const EPTkey& key) const
{
  return base_path + "ept-data/" +
    std::to_string(key.d) + "-" +
    std::to_string(key.x) + "-" +
    std::to_string(key.y) + "-" +
    std::to_string(key.z) + ".laz";
}

std::string EPTio::hierarchy_path(const EPTkey& key) const
{
  return base_path + "ept-hierarchy/" +
    std::to_string(key.d) + "-" +
    std::to_string(key.x) + "-" +
    std::to_string(key.y) + "-" +
    std::to_string(key.z) + ".json" + query_string;
}

static std::string read_file_contents_impl(const std::string& path)
{
  if (is_remote(path))
  {
#ifdef USING_GDAL
    // Use GDAL VSI for remote files
    std::string vsi_path = path;
    if (path.compare(0, 4, "http") == 0)
      vsi_path = "/vsicurl/" + path;

    VSILFILE* fp = VSIFOpenL(vsi_path.c_str(), "rb");
    if (!fp)
      throw std::runtime_error("Cannot open remote file: " + without_query(path));

    // Read in chunks — seeking to end doesn't work reliably for HTTP streams
    std::string content;
    char buffer[8192];
    size_t bytes_read;
    while ((bytes_read = VSIFReadL(buffer, 1, sizeof(buffer), fp)) > 0)
      content.append(buffer, bytes_read);

    VSIFCloseL(fp);
    return content;
#else
    throw std::runtime_error("Remote EPT endpoints require GDAL support: " + without_query(path));
#endif
  }


  // Local file
  std::ifstream file(path);
  if (!file.is_open())
    throw std::runtime_error("Cannot open file: " + path);

  std::ostringstream ss;
  ss << file.rdbuf();
  return ss.str();
}

std::string EPTio::read_file_contents(const std::string& path) const
{
  return read_file_contents_impl(path);
}

void EPTio::HierarchyIndex::ensure_tiles(
    const std::vector<std::array<double, 4>>& aoi_bboxes)
{
  // Full-walk cache short-circuit. AOI-filtered walks deliberately do not
  // consult or set tiles_built — see the header doc for the reuse contract.
  if (tiles_built && aoi_bboxes.empty()) return;

  // Reset before walking. `tiles` / `total_points` are append-only inside
  // the BFS; if a previous AOI-filtered walk left partial state, a later
  // call (any AOI scope, including the no-filter full walk) must start
  // fresh or it will double-count or silently drop nodes outside the prior
  // AOI from the canonical full enumeration.
  tiles.clear();
  total_points = 0;
  walked_aoi.clear();
  tiles_built = false;  // the full walk a previous call cached is replaced by this one

  const double cube_size = cube_bounds[3] - cube_bounds[0];
  const bool has_aoi_filter = !aoi_bboxes.empty();

  // 2D-only AOI intersection: EPT octree z-extent is unbounded for our
  // purposes here, and a hierarchy node's bbox spans the full cube z-range
  // at depth 0, so we cull on xy only. This matches partition_ept's own
  // 2D cell-occupancy logic at the call site.
  auto key_intersects_aoi = [&](const EPTkey& k) -> bool {
    if (!has_aoi_filter) return true;
    const double node_size = cube_size / (double)(1 << k.d);
    const double nxmin = cube_bounds[0] + k.x * node_size;
    const double nymin = cube_bounds[1] + k.y * node_size;
    const double nxmax = nxmin + node_size;
    const double nymax = nymin + node_size;
    for (const auto& a : aoi_bboxes) {
      if (nxmax <= a[0] || nxmin >= a[2]) continue;
      if (nymax <= a[1] || nymin >= a[3]) continue;
      return true;
    }
    return false;
  };

  // Level-synchronized BFS with concurrent fetch at each level. The
  // sequential BFS paid one HTTP RTT per sub-page; on a real remote EPT
  // the hierarchy walk dominates first-read latency (~3 s for autzen-
  // classified). HTTP/2 multiplex (enabled by add_ept_endpoint) lets
  // many in-flight requests share one connection. Parsing and tile
  // accumulation stay single-threaded so `tiles` / `total_points` need
  // no locking.
  //
  // The pages of a remote endpoint are fetched by a pool of at most 8
  // threads, which live for the whole walk so that their connections serve
  // one level after the other. Without a cap, a fan-out node with hundreds
  // of sub-pages would start that many threads at once. The pages of a local
  // endpoint are read here: there is no latency to hide.
  //
  // A fetch must not call warning() / Rprintf: that is lasR's message queue
  // and R's C API, from a thread that is neither. What it has to say comes
  // back as text in its result and is raised here, on the calling thread.
  struct PageFetchResult {
    EPTkey key;
    std::string content;
    std::string warning_msg;       // emitted by the calling thread
    bool root_failure = false;     // root JSON missing → fatal
    std::string root_failure_msg;
  };

  const std::string base = base_path;
  const std::string query = query_string;
  auto fetch_page = [base, query](const EPTkey& k) -> PageFetchResult {
    PageFetchResult r;
    r.key = k;
    std::string label = base + "ept-hierarchy/" +
      std::to_string(k.d) + "-" + std::to_string(k.x) + "-" +
      std::to_string(k.y) + "-" + std::to_string(k.z) + ".json";
    try { r.content = read_file_contents_impl(label + query); return r; }
    catch (const std::exception& e) {
      const bool is_root = (k.d == 0 && k.x == 0 && k.y == 0 && k.z == 0);
      if (is_root) {
        r.root_failure = true;
        r.root_failure_msg = "Failed to read EPT hierarchy: " + label + ": " + e.what();
      } else {
        r.warning_msg = "EPT sub-hierarchy file not found: " + label;
      }
      return r;
    }
  };

  constexpr size_t max_concurrent = 8;
  std::unique_ptr<WorkerPool> pool;
  if (remote) pool.reset(new WorkerPool(max_concurrent));

  std::vector<EPTkey> frontier;
  frontier.push_back(EPTkey(0, 0, 0, 0));

  while (!frontier.empty()) {
    std::vector<EPTkey> next_frontier;

    for (size_t batch_start = 0; batch_start < frontier.size(); batch_start += max_concurrent) {
      const size_t batch_end = std::min(batch_start + max_concurrent, frontier.size());
      std::vector<EPTkey> batch;
      std::vector<std::future<PageFetchResult>> fetches;
      batch.reserve(batch_end - batch_start);
      fetches.reserve(batch_end - batch_start);

      for (size_t i = batch_start; i < batch_end; ++i) {
        EPTkey k = frontier[i];
        // Out-of-AOI subtree: skip the JSON fetch entirely. All descendants
        // of an out-of-AOI parent are themselves out-of-AOI, so there's
        // nothing in this branch we'd want to enumerate.
        if (!key_intersects_aoi(k)) continue;
        batch.push_back(k);
        if (pool) fetches.push_back(pool->submit([fetch_page, k]() { return fetch_page(k); }));
      }

      for (size_t i = 0; i < batch.size(); ++i) {
        PageFetchResult result = pool ? fetches[i].get() : fetch_page(batch[i]);
        if (result.root_failure)
          throw std::runtime_error(result.root_failure_msg);
        if (!result.warning_msg.empty())
          warning("%s\n", result.warning_msg.c_str());
        if (result.content.empty()) continue;

        nlohmann::json hierarchy = nlohmann::json::parse(result.content);
        for (auto& [key_str, value] : hierarchy.items()) {
          int d, x, y, z;
          if (sscanf(key_str.c_str(), "%d-%d-%d-%d", &d, &x, &y, &z) != 4) continue;
          EPTkey k(d, x, y, z);
          // AOI prune at child level too: a fetched parent's JSON enumerates
          // up to 8 octree children — most may sit outside the AOI even when
          // the parent overlaps it. Dropping them here keeps `tiles` /
          // `next_frontier` proportional to the AOI footprint instead of
          // the full subtree.
          if (!key_intersects_aoi(k)) continue;
          int64_t pc = value.get<int64_t>();
          if (pc > 0) {
            TileEntry t;
            t.key = k;
            t.point_count = pc;
            double node_size = cube_size / (1 << d);
            t.xmin = cube_bounds[0] + x * node_size;
            t.ymin = cube_bounds[1] + y * node_size;
            t.zmin = cube_bounds[2] + z * node_size;
            t.xmax = t.xmin + node_size;
            t.ymax = t.ymin + node_size;
            t.zmax = t.zmin + node_size;
            tiles.push_back(t);
            total_points += pc;
          } else if (pc == -1) {
            next_frontier.push_back(k);
          }
        }
      }
    }
    frontier = std::move(next_frontier);
  }

  // Only the full walk is cacheable. An AOI-filtered run leaves a partial
  // `tiles` set scoped to the caller's AOI — a future un-filtered call must
  // be allowed to re-walk.
  if (!has_aoi_filter) tiles_built = true;
  walked_aoi = aoi_bboxes;
}

bool EPTio::HierarchyIndex::covers(double xmin, double ymin, double xmax, double ymax) const
{
  if (tiles_built) return true;

  // The walk drops the nodes that only touch its rectangles, a query keeps them: strictly inside
  for (const auto& a : walked_aoi)
    if (a[0] < xmin && xmax < a[2] && a[1] < ymin && ymax < a[3]) return true;

  return false;
}

std::shared_ptr<EPTio::HierarchyIndex> EPTio::make_index() const
{
  if (!opened)
    throw std::logic_error("Internal error: EPTio not opened");

  auto idx = std::make_shared<HierarchyIndex>();
  idx->ept_metadata = ept_metadata;
  for (int i = 0; i < 6; ++i)
  {
    idx->cube_bounds[i] = cube_bounds[i];
    idx->conf_bounds[i] = conf_bounds[i];
  }
  idx->srs_wkt = srs_wkt;
  idx->srs_epsg = srs_epsg;
  idx->base_path = base_path;
  idx->query_string = query_string;
  idx->remote = remote;
  idx->probe_tile_path = probe_tile_path;
  return idx;
}

void EPTio::set_index(std::shared_ptr<const HierarchyIndex> idx)
{
  index = std::move(idx);
}

void EPTio::create(const std::string&)
{
  throw std::logic_error("EPT writing is not supported");
}

void EPTio::init(const Header*)
{
  throw std::logic_error("EPT writing is not supported");
}

bool EPTio::write_point(Point*)
{
  throw std::logic_error("EPT writing is not supported");
}

bool EPTio::is_opened()
{
  return opened;
}

int64_t EPTio::p_count()
{
  return points_read;
}

void EPTio::close()
{
  // Wait for the fetches in flight and unlink what they staged, then let the threads go: this
  // is where the connections they kept to the endpoint are closed
  cancel_prefetch();
  fetch_pool.reset();

  release_current_tile();

  tile_queue.clear();
  queried_nodes.clear();
  opened = false;
  total_points = 0;
  points_read = 0;
}

void EPTio::reset_accessor()
{
  // No accessors to reset — EPTio delegates to LASio per tile
}

void EPTio::set_depth(int depth)
{
  depth_limit = depth;
}
