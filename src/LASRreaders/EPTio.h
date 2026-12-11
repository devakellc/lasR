#ifndef EPTIO_H
#define EPTIO_H

#include "Fileio.h"
#include "PointSchema.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <string>
#include <vector>
#include <deque>
#include <cstdint>
#include <future>
#include <array>

class LASio;
class Header;
class PolygonShape;
struct Point;

class EPTio : public Fileio
{
public:
  // Octree key identifying a node in the EPT hierarchy.
  // Nested inside EPTio to avoid ODR collision with LASlib's ::EPTkey
  // (defined in lascopc.hpp) in translation units that include both headers.
  struct EPTkey
  {
    int d;
    int x;
    int y;
    int z;
    EPTkey() : d(-1), x(-1), y(-1), z(-1) {}
    EPTkey(int d, int x, int y, int z) : d(d), x(x), y(y), z(z) {}
  };

  struct TileEntry
  {
    EPTkey key;
    int64_t point_count;
    double xmin, ymin, zmin, xmax, ymax, zmax;
  };

  struct HierarchyIndex
  {
    nlohmann::json ept_metadata;
    double cube_bounds[6];
    double conf_bounds[6];
    std::string srs_wkt;
    int srs_epsg = 0;
    std::string base_path;
    std::string query_string;
    bool remote = false;
    std::string probe_tile_path;

    std::vector<TileEntry> tiles;
    int64_t total_points = 0;
    bool tiles_built = false;

    // Walk the EPT hierarchy from the root, populating `tiles` and
    // `total_points`. The default (no AOI filter) caches the full walk via
    // `tiles_built` so subsequent calls are no-ops.
    //
    // When `aoi_bboxes` is non-empty, prune the BFS to subtrees whose node
    // bbox intersects any rect in {xmin,ymin,xmax,ymax}. This is the fast
    // path for partition_ept on huge EPTs (e.g. continent-scale archives)
    // where enumerating the full hierarchy would dominate startup. The
    // result is NOT cached: tiles_built stays false so a later un-filtered
    // call still walks everything. Callers must reuse only inside the same
    // logical AOI scope.
    void ensure_tiles(const std::vector<std::array<double, 4>>& aoi_bboxes = {});

    // The rectangles the last AOI-filtered walk was restricted to, empty after a full walk
    std::vector<std::array<double, 4>> walked_aoi;

    // True if `tiles` holds every tile intersecting this box: after a full walk, or when the box
    // lies strictly inside one of the rectangles of the last AOI-filtered walk
    bool covers(double xmin, double ymin, double xmax, double ymax) const;
  };

  EPTio();
  ~EPTio();
  void open(const std::string& endpoint) override;
  void create(const std::string&) override;
  void populate_header(Header* header, bool read_first_point = false) override;
  void init(const Header*) override;
  bool read_point(Point* p) override;
  bool write_point(Point*) override;
  bool is_opened() override;
  void close() override;
  void reset_accessor() override;
  int64_t p_count() override;

  void set_depth(int depth);
  void set_aoi(const std::shared_ptr<const PolygonShape>& aoi) { this->aoi = aoi; };
  void set_index(std::shared_ptr<const HierarchyIndex> idx);

  // An index holding the metadata this reader parsed when it was opened, without any tile
  std::shared_ptr<HierarchyIndex> make_index() const;

  void query(const std::string& endpoint,
             double xmin, double ymin, double xmax, double ymax,
             double buffer, bool circle,
             std::vector<std::string> filters);

  size_t get_queried_points() const { return total_points; };

  // Footprint and point count of every node the last query selected
  struct Node { double xmin, ymin, xmax, ymax; size_t npoints; };
  const std::vector<Node>& get_queried_nodes() const { return queried_nodes; };

private:
  // What fetching one remote tile gives: the name of the /vsimem/ file that now holds its bytes,
  // or why there is none. The fetch runs on a worker thread, which may only use GDAL's file API:
  // it never opens the tile with LASlib and never prints, because lasR's messages and R's C API
  // belong to the thread that reads the points. That thread reports `failure`, opens the staged
  // file, and unlinks it once the tile is closed: closing a /vsimem/ file does not free it.
  struct TileFetch
  {
    std::string label;       // the tile, as a message names it: its path without the query string
    std::string vsimem_path; // empty when the fetch failed
    std::string failure;     // empty when it succeeded
  };

  // The threads that fetch the tiles, kept from one tile and one query to the next
  class WorkerPool;

  // For the tests, which stage a failed fetch in the queue
  friend struct EPTioTestAccess;

  void parse_ept_json();
  void traverse_hierarchy(double qxmin, double qymin, double qxmax, double qymax);
  void load_hierarchy_page(const EPTkey& key, double qxmin, double qymin, double qxmax, double qymax);
  bool open_next_tile();
  // Downloads `url` into the /vsimem/ file `vsimem_path`. Uses nothing of the reader, so that it
  // can run on a worker thread while the reader is queried again or closed. `label` names the tile
  // in a failure and `secret` is removed from whatever GDAL reports.
  static TileFetch fetch_tile(const std::string& url, const std::string& label,
                              const std::string& vsimem_path, const std::string& secret);
  void prefetch_next_tile();
  void cancel_prefetch() noexcept;
  void release_current_tile() noexcept;
  size_t fetch_threads_started() const;
  std::string read_file_contents(const std::string& path) const;
  std::string tile_path(const EPTkey& key) const;
  std::string tile_label(const EPTkey& key) const; // tile_path() without the query string, for messages
  std::string hierarchy_path(const EPTkey& key) const;
  void find_probe_tile();
  void compute_node_bounds(const EPTkey& key, double& nxmin, double& nymin, double& nzmin,
                           double& nxmax, double& nymax, double& nzmax) const;

private:
  // EPT metadata
  std::string base_path;
  std::string query_string;  // URL query params (e.g. ?token=...) for signed URLs

  // Prunes the traversal, null when there is none, with the buffer the nodes are grown by
  std::shared_ptr<const PolygonShape> aoi;
  double aoi_buffer;
  bool remote;
  bool opened;
  nlohmann::json ept_metadata;
  double cube_bounds[6];  // octree cube bounds [xmin,ymin,zmin,xmax,ymax,zmax]
  double conf_bounds[6];  // conforming data bounds
  std::string srs_wkt;
  int srs_epsg;

  // Path of a representative tile used by populate_header() to derive the LAS
  // schema via LASio. Using a real LAZ file avoids having to interpret every
  // possible EPT JSON schema naming variation.
  std::string probe_tile_path;

  // Depth control
  int depth_limit;

  // Hierarchy traversal state
  std::deque<EPTkey> tile_queue;
  std::vector<Node> queried_nodes;
  int64_t total_points;

  // Current tile reader. For a remote tile, current_vsimem_path is the /vsimem/ file holding its
  // bytes: release_current_tile() unlinks it when the tile is closed. current_label is what a
  // message calls the tile (tile_label()).
  LASio* current_tile;
  std::string current_vsimem_path;
  std::string current_label;
  // Remote tiles being fetched ahead of the one that is read, in the order of tile_queue:
  // open_next_tile() keeps `prefetch_depth` of them in flight on the threads of `fetch_pool`, so
  // their downloads overlap each other and the decoding of the current tile. AWS S3 is
  // HTTP/1.1-only (no multiplexing), so the only way to overlap is more concurrent connections;
  // depth=4 matches the saturation point we measured on usgs-lidar-public from us-east-2.
  // Configurable per-process via LASR_EPT_PREFETCH env var (default 4, clamped to [1, 32]).
  // A local tile is not fetched: it is opened where it is read.
  std::deque<std::future<TileFetch>> prefetch_queue;
  std::unique_ptr<WorkerPool> fetch_pool;
  int prefetch_depth;
  int64_t points_read;

  // Optional shared metadata index. When set via set_index, open() takes the metadata from it
  // instead of parsing ept.json, and a query it covers is served from its tiles instead of
  // walking the hierarchy again.
  std::shared_ptr<const HierarchyIndex> index;
};

#endif
