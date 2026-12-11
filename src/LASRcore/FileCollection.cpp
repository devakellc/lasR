// LASR
#include "FileCollection.h"
#include "Progress.h"
#include "error.h"
#include "print.h"
#include "Grid.h"
#include "GridPartition.h"
#include "PointSchema.h"

#ifdef USING_GDAL
#include <cpl_conv.h>
#include <cpl_vsi.h>
#include <gdal_version.h>
#endif

// To read the header of files
#include "PCDio.h"
#include "LASio.h"
#include "EPTio.h"

// STL
#include <iostream>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <set>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <unordered_set>

// To parse JSON VPC
#include <nlohmann/json.hpp>
#include <fstream>

#include <ctime>

// Define macros for cross-platform compatibility
#ifdef _WIN32
#define timegm _mkgmtime
inline void gmtime_r(const time_t* timep, std::tm* result)
{
  gmtime_s(result, timep);
}
#endif

bool is_ept_endpoint(const std::string& path)
{
  std::string p = path.substr(0, path.find('?'));
  size_t sep = p.find_last_of("/\\");
  return (sep == std::string::npos ? p : p.substr(sep + 1)) == "ept.json";
}

static bool is_remote_path(const std::string& path)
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

static std::string filename_from_url(const std::string& url)
{
  // Strip query parameters
  std::string path = url.substr(0, url.find('?'));
  // Find the last slash
  size_t pos = path.rfind('/');
  if (pos == std::string::npos) return path;
  std::string name = path.substr(pos + 1);
  // Strip .laz or .las extension, and .copc suffix if present
  size_t dot = name.rfind('.');
  if (dot != std::string::npos) name = name.substr(0, dot);
  if (name.size() > 5 && name.substr(name.size() - 5) == ".copc")
    name = name.substr(0, name.size() - 5);
  return name;
}

// Tunes GDAL's virtual file system for reading one remote EPT endpoint and
// undoes the tuning when destroyed. FileCollection holds it, so it lasts for
// one exec(). Without it, every /vsicurl/ open lists the parent "directory"
// first (about 10x more HTTP requests than the range fetch itself), and
// overlapping AOI sub-queries re-fetch the same bytes. Measured on
// autzen-classified with concurrent_files(4): warm-cache reads 42 s -> 0.9 s,
// cold-cache reads 43 s -> 13 s.
//
// - GDAL_DISABLE_READDIR_ON_OPEN is read per path by /vsicurl/ since GDAL 3.6,
//   so it is scoped to the endpoint prefix with VSISetPathSpecificOption and
//   other datasets keep their sidecar-file discovery. Older GDAL only reads it
//   globally.
// - GDAL_HTTP_MULTIPLEX, VSI_CACHE and VSI_CACHE_SIZE are only read with
//   CPLGetConfigOption, so they are set process-wide while this object lives.
//
// A value the user already set (environment variable, CPLSetConfigOption or
// path-specific option) is never overridden, and on destruction an option is
// removed only if it still holds the value set here.
class EptGdalTuning
{
public:
  explicit EptGdalTuning(const std::string& prefix) : prefix(prefix)
  {
#ifdef USING_GDAL
    set_path_option("GDAL_DISABLE_READDIR_ON_OPEN", "EMPTY_DIR");
    set_global_option("GDAL_HTTP_MULTIPLEX", "YES");
    set_global_option("VSI_CACHE", "TRUE");
    set_global_option("VSI_CACHE_SIZE", "67108864");  // 64 MiB
#endif
  }

  ~EptGdalTuning()
  {
#ifdef USING_GDAL
#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3,6,0)
    for (const auto& kv : path_options)
    {
      const char* current = VSIGetPathSpecificOption(prefix.c_str(), kv.first.c_str(), nullptr);
      if (current != nullptr && kv.second == current)
        VSISetPathSpecificOption(prefix.c_str(), kv.first.c_str(), nullptr);
    }
#endif
    for (const auto& kv : global_options)
    {
      const char* current = CPLGetConfigOption(kv.first.c_str(), nullptr);
      if (current != nullptr && kv.second == current)
        CPLSetConfigOption(kv.first.c_str(), nullptr);
    }
#endif
  }

  EptGdalTuning(const EptGdalTuning&) = delete;
  EptGdalTuning& operator=(const EptGdalTuning&) = delete;

private:
#ifdef USING_GDAL
  void set_path_option(const char* key, const char* value)
  {
#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3,6,0)
    // Falls back to CPLGetConfigOption(), so this also sees global and environment values
    if (VSIGetPathSpecificOption(prefix.c_str(), key, nullptr) != nullptr) return;
    VSISetPathSpecificOption(prefix.c_str(), key, value);
    path_options.emplace_back(key, value);
#else
    set_global_option(key, value);
#endif
  }

  void set_global_option(const char* key, const char* value)
  {
    if (CPLGetConfigOption(key, nullptr) != nullptr) return;
    CPLSetConfigOption(key, value);
    global_options.emplace_back(key, value);
  }
#endif

  std::string prefix;
  std::vector<std::pair<std::string, std::string>> path_options;
  std::vector<std::pair<std::string, std::string>> global_options;
};

// VSI path prefix under which GDAL sees every file of an EPT endpoint: the
// directory holding ept.json, with http(s) URLs mapped to /vsicurl/ as EPTio
// and LASio do when they open them.
static std::string ept_vsi_prefix(const std::string& endpoint)
{
  std::string dir = endpoint.substr(0, endpoint.find('?'));
  size_t pos = dir.rfind('/');
  dir = (pos == std::string::npos) ? std::string() : dir.substr(0, pos + 1);
  if (dir.compare(0, 7, "http://") == 0 || dir.compare(0, 8, "https://") == 0)
    dir = "/vsicurl/" + dir;
  return dir;
}

// A group of the spatial index: a node of its map and the heap block of its intervals
#define GROUP_BYTES 64

// How many times a layout may be shrunk on the density of its densest tile
#define AUTO_CHUNK_PASSES 4

// Bytes a chunk holds per square metre it covers, at a given density of points
static double bytes_per_m2(double density, double bytes_per_point, double bytes_per_area)
{
  double bytes = density*bytes_per_point + bytes_per_area;

  // A point cloud that is held is also indexed
  if (bytes_per_point > 0)
  {
    double res = GridPartition::guess_resolution_from_density(density);
    bytes += MIN(density, 1.0/(res*res))*GROUP_BYTES + density*sizeof(Interval);
  }

  return bytes;
}

bool FileCollection::read(const std::vector<std::string>& files, bool progress, bool inspection)
{
  this->inspection = inspection;
  if (files.size() == 0)
  {
    last_error = "There is no file to read";
    return false;
  }

  Progress pb;
  pb.set_total(files.size());
  pb.set_prefix("Read files headers");
  pb.set_display(progress);

  // A local file that cannot be read is discarded like an empty one. A remote one may be a network failure
  int discarded = 0;
  auto discard = [&discarded, this](const std::string& f)
  {
    warning("File %s cannot be read and was discarded: %s\n", f.c_str(), last_error.c_str());
    discarded_files.push_back({f, last_error, true});
    discarded++;
  };

  for (auto& file : files)
  {
    pb++;
    pb.show();
    PathType type = parse_path(file);

    // A LAS, LAZ, or remote LAS/LAZ file
    if (type == PathType::LASFILE || type == PathType::REMOTELASFILE)
    {
      if (!add_las_file(file))
      {
        if (type == PathType::REMOTELASFILE) return false;
        discard(file);
      }
    }
    else if (type == PathType::EPTFILE || type == PathType::REMOTEEPTFILE)
    {
      if (!add_ept_endpoint(file)) return false;
    }
    else if (type == PathType::PCDFILE)
    {
      if (!add_pcd_file(file)) discard(file);
    }
    // A virtual point cloud file
    else if (type == PathType::VPCFILE)
    {
      if (files.size() > 1)
      {
        last_error = "Virtual point cloud file detected mixed with other content";
        return false;
      }
      if (!read_vpc(file))
      {
        return false;
      }
    }
    else if (type == PathType::LAXFILE) // # nocov
    {
      // nothing to do, just skip
    }
    else if (type == PathType::DIRECTORY)
    {
      for (const auto& entry : std::filesystem::directory_iterator(file))
      {
        if (entry.is_regular_file())
        {
          std::string f = entry.path().string();
          PathType type = parse_path(f);
          bool success = true;

          if (type == LASFILE)
            success = add_las_file(f);
          else if (type == PCDFILE)
            success = add_pcd_file(f);
          else if (inspection && type == EPTFILE)
          {
            last_error = "Inspection metadata unavailable: EPT directory metadata is not opened: " + f;
            return false;
          }

          if (!success) discard(f);
        }
      }
    }
    else if (type == PathType::MISSINGFILE)
    {
      last_error = "File not found: " + file;
      return false;
    }
    else
    {
      last_error = "Unknown file type: " + file;
      return false;
    }
  }

  pb.done();

  // Fix #160 with empty folders. When every file was discarded the reason of the last one is the error
  if (this->files.size() == 0)
  {
    if (discarded == 0) last_error = "There is no file to read";
    return false;
  }

  // Check the signatures. A collection holds one format, or LAS mixed with EPT.
  // LASF covers both .las and .laz: the file signature is the same for both, the
  // compression lives in point_data_format, not in this field.
  std::set<std::string> signatures;
  for (const auto& h : headers) signatures.insert(h.signature);

  bool valid = signatures.size() == 1 ||
               (signatures.size() == 2 && signatures.count("LASF") && signatures.count("EPTF"));
  if (!valid)
  {
    last_error = "Impossible to mix different file formats";
    return false;
  }

  // Check if all headers have the same CRS
  const CRS& referenceCRS = headers[0].crs; // Take the CRS of the first header
  bool allSameCRS = std::all_of(headers.begin(), headers.end(), [&referenceCRS](const Header& h) { return h.crs == referenceCRS; });
  crs = referenceCRS;
  if (!allSameCRS)
  {
    // The extents are reprojected with PROJ, which may fetch the grids it misses. An inspection
    // must not download: it stops here
    if (inspection && proj_network_enabled())
    {
      last_error = PROJ_NETWORK_REFUSAL;
      return false;
    }

    warning("mix CRS found. The extents are expressed in the CRS of the first file\n");
    if (!harmonize_extents()) return false;
  }

  return true;
}

// Express the collection bbox and the spatial index in the CRS of the collection. The
// headers keep their native extent: that is what the reader queries the files with.
bool FileCollection::harmonize_extents()
{
  if (!crs.is_valid())
  {
    last_error = "mixed CRS but the first file has no CRS to express the extents in";
    return false;
  }

  xmin = std::numeric_limits<double>::max();
  ymin = std::numeric_limits<double>::max();
  xmax = std::numeric_limits<double>::lowest();
  ymax = std::numeric_limits<double>::lowest();

  for (size_t i = 0 ; i < headers.size() ; i++)
  {
    const Header& h = headers[i];
    double x0 = h.min_x, y0 = h.min_y, x1 = h.max_x, y1 = h.max_y;

    if (!(h.crs == crs))
    {
      if (!h.crs.is_valid())
      {
        last_error = "mixed CRS but '" + files[i].string() + "' has no CRS";
        return false;
      }

      if (!reproject_bbox(h.crs, crs, x0, y0, x1, y1))
      {
        last_error = "cannot express the extent of '" + files[i].string() + "' in the CRS of the collection";
        return false;
      }
    }

    file_index.set(i, x0, y0, x1, y1);

    if (xmin > x0) xmin = x0;
    if (ymin > y0) ymin = y0;
    if (xmax < x1) xmax = x1;
    if (ymax < y1) ymax = y1;
  }

  return true;
}

bool FileCollection::read_vpc(const std::string& filename)
{
  clear();
  use_dataframe = false;
  use_vpc = true;

  // Get the parent file to resolve relative path later
  std::filesystem::path parent_folder = std::filesystem::path(filename).parent_path();

  try
  {
    // read the JSON file
    std::ifstream file(filename);
    nlohmann::json vpc = nlohmann::json::parse(file);

    // Check that it has a FeatureCollection property
    if (vpc.find("type") == vpc.end() || vpc["type"] != "FeatureCollection")
    {
      last_error = "The input file is not a virtual point cloud file"; // # nocov
      return false; // # nocov
    }

    // Check that it has a feature property
    if (vpc.find("features") == vpc.end())
    {
      last_error = "Missing 'features' key in the virtual point cloud file"; // # nocov
      return false; // # nocov
    }

    // Track whether every feature provides a 3D bbox. If some do and
    // some don't, the catalog's accumulated z-bounds would only cover
    // a subset of files while point counts cover all of them — this
    // produces a wrong octree size on merged COPC writes. Reject the
    // mix loudly instead of silently producing skewed output.
    int n_features_with_z = 0;
    int n_features_total = 0;

    // Loop over the features to read the file paths and bounding boxes
    for (const auto& feature : vpc["features"])
    {
      if (!feature.contains("type") || !feature.contains("stac_version") || !feature.contains("assets") || !feature.contains("properties"))
      {
        last_error = "Malformed virtual point cloud file: missing properties"; // # nocov
        return false; // # nocov
      }

      if (feature["type"] != "Feature")
      {
        last_error = "Malformed virtual point cloud file: 'type' is not equal to 'Feature'"; // # nocov
        return false; // # nocov
      }

      if (feature["assets"].empty() || feature["properties"].empty())
      {
        last_error = "Malformed virtual point cloud file: empty 'assets' or 'properties"; // # nocov
        return false; // # nocov
      }

      if (feature["stac_version"] != "1.0.0")
      {
        last_error = "Unsupported STAC version: " + feature["stac_version"].get<std::string>(); // # nocov
        return false; // # nocov
      }

      // Find the path to the file and resolve relative path
      auto first_asset = *feature["assets"].begin();
      std::string file_path = first_asset["href"];
      if (!is_remote_path(file_path))
      {
        file_path = std::filesystem::weakly_canonical(parent_folder / file_path).string();
      }

      // pc:count via 64-bit. STAC's pointcloud extension says the field is
      // an integer with no upper bound; reading as int silently truncates
      // catalogs over ~2.1B points, which would mis-size the merged COPC
      // octree's auto max_depth.
      uint64_t pccount = feature["properties"]["pc:count"].get<uint64_t>();

      // Get the CRS either in WKT or EPSG
      std::string wkt = feature["properties"].value("proj:wkt2", "");
      int epsg = feature["properties"].value("proj:epsg", 0);

      // Read the bounding box. If not found fall back to regular file reading
      auto optbbox = feature["properties"].find("proj:bbox");
      if (optbbox == feature["properties"].end())
      {
        // # nocov start
        if (!add_las_file(file_path))
        {
          return false;
        }
        continue;
        // # nocov end
      }

      // We are sure there is a bbox. STAC proj:bbox is [minx,miny,minz,maxx,maxy,maxz]
      // for 3D and [minx,miny,maxx,maxy] for 2D. Read z when available so the
      // FileCollection's union z-bounds are tight; merged COPC outputs need all
      // three axes to size the octree correctly.
      auto bbox = feature["properties"]["proj:bbox"];
      double min_x, min_y, max_x, max_y;
      double min_z = 0.0, max_z = 0.0;
      bool have_z = false;
      if (bbox.size() == 6)
      {
        min_x = bbox[0].get<double>();
        min_y = bbox[1].get<double>();
        min_z = bbox[2].get<double>();
        max_x = bbox[3].get<double>();
        max_y = bbox[4].get<double>();
        max_z = bbox[5].get<double>();
        have_z = true;
      }
      else if (bbox.size() == 4)
      {
        min_x = bbox[0].get<double>();
        min_y = bbox[1].get<double>();
        max_x = bbox[2].get<double>();
        max_y = bbox[3].get<double>();
      }
      else
      {
        last_error = "Malformed virtual point cloud file: proj:bbox should be 2D or 3D"; // # nocov
        return false; // # nocov
      }

      bool spatial_index = feature["properties"].value("index:indexed", false); // backward compatibility

      Header h;
      h.min_x = min_x;
      h.min_y = min_y;
      h.max_x = max_x;
      h.max_y = max_y;
      if (have_z)
      {
        h.min_z = min_z;
        h.max_z = max_z;
      }
      h.number_of_point_records = pccount;
      h.spatial_index = spatial_index;
      h.signature = "LASF";
      if (epsg != 0) h.crs = CRS(epsg);
      if (!wkt.empty()) h.crs = CRS(wkt);

      headers.push_back(h);
      files.push_back(file_path);
      noprocess.push_back(false);
      file_index.add(h.min_x, h.min_y, h.max_x, h.max_y);

      if (xmin > h.min_x) xmin = h.min_x;
      if (ymin > h.min_y) ymin = h.min_y;
      if (xmax < h.max_x) xmax = h.max_x;
      if (ymax < h.max_y) ymax = h.max_y;
      if (have_z)
      {
        if (zmin > h.min_z) zmin = h.min_z;
        if (zmax < h.max_z) zmax = h.max_z;
        n_features_with_z++;
      }
      n_features_total++;
    }

    if (n_features_with_z != 0 && n_features_with_z != n_features_total)
    {
      last_error = "Malformed virtual point cloud file: " +
        std::to_string(n_features_with_z) + " of " +
        std::to_string(n_features_total) + " features carry a 3D proj:bbox; "
        "the rest are 2D. Mixed 4D/6D bboxes produce a partial z range over "
        "only some inputs while point counts cover all of them, which sizes "
        "the merged COPC octree incorrectly. Make every feature's "
        "properties.proj:bbox 6-element [minx, miny, minz, maxx, maxy, maxz].";
      return false;
    }
  }
  catch (const std::ifstream::failure& e)
  {
    last_error = std::string("Failed to read JSON file: ") + e.what(); // # nocov
    return false; // # nocov
  }
  catch (const nlohmann::json::parse_error& e)
  {
    last_error = std::string("JSON parsing error: ") + e.what();
    return false;
  }
  catch (const std::exception& e)
  {
    last_error = std::string("An unexpected error occurred in read_vpc(): ") + e.what(); // # nocov
    return false; // # nocov
  }

  return true;
}

bool FileCollection::write_vpc(const std::string& vpcfile, const CRS& crs, bool absolute_path, bool use_gpstime)
{
  if (use_dataframe)
  {
    last_error = "Cannot write a virtual point cloud file with a data.frame"; // # nocov
    return false; // # nocov
  }

  // A VPC lists files and an in-memory point cloud has none
  if (!headers.empty() && get_format() == XPTR)
  {
    last_error = "Cannot write a virtual point cloud file with an in-memory point cloud";
    return false;
  }

  if (!crs.is_valid())
  {
    last_error = "Invalid CRS. Cannot write a VPC file";
    return false;
  }

  std::filesystem::path output_path = vpcfile;

  if (output_path.extension() != ".vpc")
  {
    last_error = "The virtual point cloud must have the extension '.vpc'"; // # nocov
    return false; // # nocov
  }

  output_path = output_path.parent_path();

  std::ofstream output(vpcfile);
  if (!output.good())
  {
    last_error = std::string("Failed to create file: ") + vpcfile; // # nocov
    return false; // # nocov
  }

  std::string wkt = crs.get_wkt();

  std::ostringstream oss;
  oss << std::quoted(wkt);
  wkt = oss.str();
  int epsg = crs.get_epsg();

  // Mmmm.... boost property_tree is not able to write numbers... will do everything by hand
  auto autoquote = [](const std::string& str) { return '"' + str + '"'; };

  output << "{" << std::endl;
  output << "  \"type\": \"FeatureCollection\"," << std::endl;
  output << "  \"features\": [" << std::endl;

  for (int i = 0 ; i < get_number_files() ; i++)
  {
    std::filesystem::path file = files[i];
    std::string relative_path = file.string();
    if (!absolute_path)
    {
      std::string relative = std::filesystem::relative(file, output_path).string();
      if (!relative.empty())
      {
        relative_path = "./" + relative;
        std::replace(relative_path.begin(), relative_path.end(), '\\', '/'); // avoid problem of backslash on windows
      }
    }

    const Header& h = headers[i];

    Rectangle bbox = {h.min_x, h.min_y, h.max_x, h.max_y};
    uint64_t n = h.number_of_point_records;
    bool index = h.spatial_index;
    double zmin = h.min_z;
    double zmax = h.max_z;

    std::string date;
    int year = h.file_creation_year;
    int doy = h.file_creation_day;

    if (use_gpstime)
    {
      if (h.adjusted_standard_gps_time)
      {
        if (h.gpstime == 0)
        {
          warning("The GPS time of the first point is 0. Cannot use GPS time to assign a date.");
        }
        else
        {
          auto date = h.gpstime_date();
          year = date.first;
          doy = date.second;
        }
      }
      else
      {
        warning("The GPS time is not recorded as Adjusted Standard GPS Time but as GPS Week Time. Cannot use GPS time to assign a date.");
      }
    }

    if (year > 0)
    {
      // Initialize the tm structure to represent January 1st of the given year
      std::tm timeinfo = {};
      timeinfo.tm_year = year - 1900;
      timeinfo.tm_mon = 0; // January
      timeinfo.tm_mday = 1; // 1st day

      // Convert tm structure to time_t (seconds since epoch)
      time_t first_day_of_year = timegm(&timeinfo);

      // Add the day of the year (doy - 1) days to the first day of the year
      time_t desired_day = first_day_of_year + doy * 86400; // 86400 seconds in a day

      // Convert the resulting time_t back to tm structure
      gmtime_r(&desired_day, &timeinfo);

      // Format the date
      char buffer[26];
      strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &timeinfo);
      date = std::string(buffer);date = std::string(buffer);
    }
    else
    {
      date = "0-01-01T00:00:00Z";
    }

    PointXY A = {bbox.minx, bbox.miny};
    PointXY B = {bbox.maxx, bbox.miny};
    PointXY C = {bbox.maxx, bbox.maxy};
    PointXY D = {bbox.minx, bbox.maxy};
    OGRSpatialReference oTargetSRS;
    OGRSpatialReference oSourceSRS;
    oTargetSRS.importFromEPSG(4979);
    oTargetSRS.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    oSourceSRS = crs.get_crs();
    OGRCoordinateTransformation *poTransform = OGRCreateCoordinateTransformation(&oSourceSRS, &oTargetSRS);
    // STAC's top-level "bbox" lives in WGS 84 (EPSG:4979). Transform a
    // mutable copy of the source z so the source-CRS z values stay
    // available for properties.proj:bbox below — feeding the transformed
    // values into proj:bbox while x/y are kept in source coords would
    // make proj:bbox internally inconsistent if the vertical transform
    // shifts z.
    double top_zmin = zmin;
    double top_zmax = zmax;
    double z_throwaway = 0;
    if (!poTransform->Transform(1, &A.x, &A.y, &top_zmin) ||
        !poTransform->Transform(1, &B.x, &B.y, &z_throwaway) ||
        !poTransform->Transform(1, &C.x, &C.y, &top_zmax) ||
        !poTransform->Transform(1, &D.x, &D.y, &z_throwaway))
    {
      last_error = "Transformation of the bounding in WGS 84 failed!";
      return false;
    }

    char buffer[1024];
    snprintf(buffer, sizeof(buffer), "[ [%.9lf,%.9lf], [%.9lf,%.9lf], [%.9lf,%.9lf], [%.9lf,%.9lf], [%.9lf,%.9lf] ]", A.x, A.y, B.x, B.y, C.x, C.y, D.x, D.y, A.x, A.y);
    std::string geometry(buffer);
    snprintf(buffer, sizeof(buffer), "[%.9lf, %.9lf, %.3lf, %.9lf, %.9lf, %.3lf]", MIN(A.x, D.x), MIN(A.y, B.y), top_zmin, MAX(B.x, C.x), MAX(C.y, D.y), top_zmax);
    std::string sbbox(buffer);

    std::string id = file.stem().string();
    if (file.extension() == ".laz" && id.size() > 5 && id.substr(id.size() - 5) == ".copc") {
      id = id.substr(0, id.size() - 5);
    }

    output << "  {" << std::endl;
    output << "    \"type\": \"Feature\"," << std::endl;
    output << "    \"stac_version\": \"1.0.0\"," << std::endl;
    output << "    \"stac_extensions\": [" << std::endl;
    output << "      \"https://stac-extensions.github.io/pointcloud/v2.0.0/schema.json\"," << std::endl;
    output << "      \"https://stac-extensions.github.io/projection/v1.1.0/schema.json\"" << std::endl;
    output << "     ]," << std::endl;
    output << "    \"id\": " << autoquote(id) << "," << std::endl;
    output << "    \"geometry\": {" << std::endl;
    output << "      \"coordinates\": [" << std::endl;
    output << "        " << geometry << std::endl;
    output << "      ]," << std::endl;
    output << "      \"type\": \"Polygon\"" << std::endl;
    output << "    }," << std::endl;
    output << "    \"bbox\": " << sbbox << "," << std::endl;
    output << "    \"properties\": {" << std::endl;
    output << "      \"datetime\": " << autoquote(date) << "," << std::endl;
    output << "      \"pc:count\": " << n << "," << std::endl;;
    output << "      \"pc:type\": " << "\"lidar\"" << ","<< std::endl;
    if (index) output << "      \"index:indexed\": " << "true," << std::endl;
    // 6-element STAC proj:bbox = [minx, miny, minz, maxx, maxy, maxz]. The
    // older 4-element form is allowed by the spec but loses z, and lasR's
    // own VPC reader (read_vpc) only inspects properties.proj:bbox — not
    // the top-level "bbox" field — when populating the FileCollection's
    // 3D bounds. A 4D properties.proj:bbox round-tripped into a merged
    // COPC write produces no z bounds, which then disables the union
    // bbox/count override on the writer side and falls back to file-1's
    // bbox alone.
    output << "      \"proj:bbox\": ["
           << std::fixed << std::setprecision(3)
           << bbox.minx << ", " << bbox.miny << ", " << zmin << ", "
           << bbox.maxx << ", " << bbox.maxy << ", " << zmax
           << "]," << std::endl;
    if (!wkt.empty()) output << "      \"proj:wkt2\": " << wkt;
    if (epsg != 0) output << "," << std::endl << "      \"proj:epsg\": " << epsg << std::endl;
    output << "    }," << std::endl;
    output << "    \"links\": []," << std::endl;
    output << "    \"assets\": {" << std::endl;
    output << "      \"data\": {" << std::endl;
    output << "      \"href\": " << autoquote(relative_path) << "," << std::endl;
    output << "      \"roles\": [\"data\"]" << std::endl;
    output << "      }" << std::endl;
    output << "    }" << std::endl;
    output << "  }";

    if (i < (int)files.size()-1)
      output << ",";

    output << std::endl;
  }

  output << "  ]" << std::endl;
  output << "}";

  // The last bytes reach the disk when the file is closed: a disk that filled up shows there
  output.close();
  if (output.fail())
  {
    last_error = std::string("Failed to write file: ") + vpcfile;
    return false;
  }

  return true;
}

void FileCollection::add_query(double xmin, double ymin, double xmax, double ymax)
{
  add_query(xmin, ymin, xmax, ymax, false);
}

void FileCollection::add_query(double xmin, double ymin, double xmax, double ymax, bool strict_clip)
{
  add_query(xmin, ymin, xmax, ymax, strict_clip, std::nan(""), std::nan(""));
}

void FileCollection::add_query(double xmin, double ymin, double xmax, double ymax,
                               bool strict_clip,
                               double owner_xmax, double owner_ymax)
{
  QueryRecord q;
  q.shape       = std::unique_ptr<Shape>(new Rectangle(xmin, ymin, xmax, ymax));
  q.strict_clip = strict_clip;
  q.owner_xmax  = owner_xmax;
  q.owner_ymax  = owner_ymax;
  queries.push_back(std::move(q));
}

void FileCollection::add_query(double xcenter, double ycenter, double radius)
{
  add_query(xcenter, ycenter, radius, false);
}

void FileCollection::add_query(double xcenter, double ycenter, double radius, bool strict_clip)
{
  QueryRecord q;
  q.shape       = std::unique_ptr<Shape>(new Circle(xcenter, ycenter, radius));
  q.strict_clip = strict_clip;
  // owner_xmax / owner_ymax default to NaN; circles never carry an
  // owner override (partition_ept passes circles through unchanged).
  queries.push_back(std::move(q));
}

bool FileCollection::set_aoi(const std::string& wkt)
{
  if (wkt.empty())
  {
    aoi = nullptr;
    return true;
  }

  std::string error;
  PolygonShape* shape = PolygonShape::from_wkt(wkt, error);

  if (shape == nullptr)
  {
    last_error = "Invalid area of interest: " + error;
    return false;
  }

  aoi.reset(shape);

  return true;
}

bool FileCollection::add_las_file(std::string file, bool noprocess)
{
  std::replace(file.begin(), file.end(), '\\', '/' );

  if (inspection && is_remote_path(file))
  {
    last_error = "Inspection metadata unavailable: remote LAS metadata is not opened: " + file;
    return false;
  }

  Header header;
  LASio reader;

  try
  {
    reader.open(file);
    reader.populate_header(&header, !inspection);
    reader.close();
  }
  catch (const std::exception& e)
  {
    last_error = e.what();
    return false;
  }

  if (header.number_of_point_records == 0)
  {
    warning("File %s containing 0 point was discarded.\n", file.c_str());
    discarded_files.push_back({file, "the file contains 0 point", false});
    return true;
  }

  add_header(header, noprocess);
  files.push_back(file);

  use_dataframe = false;
  return true;
}

bool FileCollection::add_pcd_file(std::string file, bool noprocess)
{
  std::replace(file.begin(), file.end(), '\\', '/' );

  Header header;
  PCDio reader;
  reader.preread_bbox = !inspection;

  try
  {
    reader.open(file);
    reader.populate_header(&header);
    reader.close();
  }
  catch (const std::exception& e)
  {
    last_error = e.what();
    return false;
  }

  add_header(header, noprocess);
  files.push_back(file);

  use_dataframe = false;
  return true;
}

bool FileCollection::add_ept_endpoint(std::string path, bool noprocess)
{
  if (inspection)
  {
    last_error = "Inspection metadata unavailable: EPT metadata is not opened: " + path;
    return false;
  }

  std::replace(path.begin(), path.end(), '\\', '/');

  // Tune GDAL/VSI for a remote endpoint until this collection is destroyed. A local ept.json is
  // read without touching any GDAL option.
  if (is_remote_path(path))
    ept_gdal_tunings.emplace_back(new EptGdalTuning(ept_vsi_prefix(path)));

  Header header;
  auto reader = std::make_unique<EPTio>();

  try
  {
    reader->open(path);
    reader->populate_header(&header);
  }
  catch (const std::exception& e)
  {
    last_error = e.what();
    return false;
  }

  // The metadata the reader just parsed, shared with the readers of the chunks so they do not parse
  // ept.json again, and with partition_ept, which walks the hierarchy into it once
  ept_indexes[path] = reader->make_index();

  // Left open: estimate_points() queries it directly instead of re-parsing ept.json each time
  ept_readers[path] = std::move(reader);

  add_header(header, noprocess);
  files.push_back(path);

  use_dataframe = false;
  return true;
}


#ifdef USING_R
// Special to build a FileCollection from a data.frame in R
void FileCollection::add_dataframe(double xmin, double ymin, double xmax, double ymax, int npoints)
{
  Header h;
  h.min_x = xmin;
  h.min_y = ymin;
  h.max_x = xmax;
  h.max_y = ymax;
  h.number_of_point_records = npoints;
  h.signature = "data.frame";

  add_header(h);
  files.push_back("data.frame");

  use_dataframe = true;
}

void FileCollection::add_xptr(Header header)
{
  header.signature = "xptr";
  add_header(header);
  files.push_back("xptr");

  use_dataframe = false;
}
#endif

bool FileCollection::add_header(const Header& header, bool noprocess)
{
  headers.push_back(header);

  if (xmin > header.min_x) xmin = header.min_x;
  if (ymin > header.min_y) ymin = header.min_y;
  if (xmax < header.max_x) xmax = header.max_x;
  if (ymax < header.max_y) ymax = header.max_y;
  if (zmin > header.min_z) zmin = header.min_z;
  if (zmax < header.max_z) zmax = header.max_z;

  this->noprocess.push_back(noprocess);
  this->file_index.add(header.min_x, header.min_y, header.max_x, header.max_y);

  return true;
}

bool FileCollection::set_noprocess(const std::vector<bool>& b)
{
  if (b.size() != files.size())
  {
    last_error = "the vector indicating if a file is used as buffer only is not the same size as the vector of files"; // # nocov
    return false; // # nocov
  }

  noprocess = b;
  return true;
}

void FileCollection::tile_extent(double exmin, double eymin, double exmax, double eymax, double size, std::vector<Shape*>& tiles) const
{
  double gxmin = MAX(xmin, exmin);
  double gymin = MAX(ymin, eymin);
  double gxmax = MIN(xmax, exmax);
  double gymax = MIN(ymax, eymax);

  if (gxmin > gxmax || gymin > gymax) return;

  Grid grid(gxmin, gymin, gxmax, gymax, size);
  for (int i = 0 ; i < grid.get_ncells() ; i++)
  {
    double x = grid.x_from_cell(i);
    double y = grid.y_from_cell(i);
    double hsize = size/2;

    // The grid snaps to a lattice of its own resolution, so the border tiles overflow the extent
    double txmin = MAX(x-hsize, gxmin);
    double tymin = MAX(y-hsize, gymin);
    double txmax = MIN(x+hsize, gxmax);
    double tymax = MIN(y+hsize, gymax);

    if (txmin >= txmax || tymin >= tymax) continue;
    if (!file_index.has_overlap(txmin, tymin, txmax, tymax)) continue;
    if (aoi != nullptr && !aoi->intersects(txmin, tymin, txmax, tymax)) continue;

    tiles.push_back(new Rectangle(txmin, tymin, txmax, tymax));
  }
}

// Adds the number of cells tile_extent() walks for an extent, computed in doubles. False when the
// grid cannot be counted
bool FileCollection::tile_cells(double exmin, double eymin, double exmax, double eymax, double size, double& cells) const
{
  double gxmin = MAX(xmin, exmin);
  double gymin = MAX(ymin, eymin);
  double gxmax = MIN(xmax, exmax);
  double gymax = MIN(ymax, eymax);

  // tile_extent() tiles nothing outside the collection
  if (gxmin > gxmax || gymin > gymax) return true;

  double left = std::round((gxmin - 0.5 * size) / size) * size;
  double right = std::round((gxmax - 0.5 * size) / size) * size + size;
  double bottom = std::round((gymin - 0.5 * size) / size) * size;
  double top = std::round((gymax - 0.5 * size) / size) * size + size;
  double ncols = std::round((right - left) / size);
  double nrows = std::round((top - bottom) / size);

  if (!std::isfinite(ncols) || !std::isfinite(nrows) || ncols < 1 || nrows < 1) return false;

  cells += ncols * nrows;
  return std::isfinite(cells);
}

bool FileCollection::set_chunk_size(double size)
{
  return set_chunk_size(size, false);
}

bool FileCollection::set_chunk_size(double size, bool strict_clip)
{
  if (inspection && !has_complete_bounds())
  {
    last_error = "Cannot plan chunks without complete input bounds";
    return false;
  }

  if (inspection && (!std::isfinite(size) || size < 0))
  {
    last_error = "Inspection chunk size must be finite and nonnegative";
    return false;
  }

  chunk_size = 0;

  // Tiles are queries, and a query reads every file it overlaps. The parser refuses a chunk size
  // before it gets here: this keeps the collection safe from another caller
  if (size > 0 && independent_files)
  {
    last_error = "independent_files requires buffer = 0 and chunk = 0"; // # nocov
    return false; // # nocov
  }

  if (size > 0)
  {
    // The queries of an area of interest are the bounding boxes of its polygons: they are ours to
    // tile. Any other query is a region the user asked for and must be read as it is.
    if (queries.size() > 0 && aoi == nullptr)
    {
      last_error = "Impossible to set chunk size with queries";
      return false;
    }

    if (inspection)
    {
      // Check the same rounded grids as Grid without unsafe int conversions or
      // constructing an unbounded number of inspection queries. The extents are
      // the ones tiled below: the collection, or each polygon of an area of interest.
      double cells = 0;
      bool valid = true;

      if (aoi == nullptr)
        valid = tile_cells(xmin, ymin, xmax, ymax, size, cells);
      else
        for (const auto& q : queries) valid = valid && tile_cells(q.shape->xmin(), q.shape->ymin(), q.shape->xmax(), q.shape->ymax(), size, cells);

      if (!valid || cells > 100000)
      {
        last_error = "Inspection chunk limit: the grid must contain between 1 and 100000 cells";
        return false;
      }
    }

    chunk_size = size;

    // Each polygon is tiled in its own bounding box. Tiling the bounding box of the whole area of
    // interest instead would walk a grid spanning the gaps between distant polygons.
    std::vector<Shape*> tiles;

    if (aoi == nullptr)
      tile_extent(xmin, ymin, xmax, ymax, size, tiles);
    else
      for (const auto& q : queries) tile_extent(q.shape->xmin(), q.shape->ymin(), q.shape->xmax(), q.shape->ymax(), size, tiles);

    // An area of interest outside the collection keeps its own empty chunk
    if (tiles.empty()) return true;

    std::vector<QueryRecord> replacement;
    for (auto p : tiles)
    {
      QueryRecord r;
      r.shape.reset(p);
      r.strict_clip = strict_clip;
      replacement.push_back(std::move(r));
    }
    queries.swap(replacement);
  }

  return true;
}

size_t FileCollection::get_point_size() const
{
  return headers.empty() ? 0 : headers[0].schema.total_point_size;
}

size_t FileCollection::estimate_points(double qxmin, double qymin, double qxmax, double qymax)
{
  density_nodes.clear();

  double npoints = 0;
  for (size_t i = 0 ; i < headers.size() ; i++)
  {
    const Header& h = headers[i];
    if (h.max_x < qxmin - buffer || h.min_x > qxmax + buffer || h.max_y < qymin - buffer || h.min_y > qymax + buffer)
      continue;

    // An EPT header counts no point. Its hierarchy knows exactly how many the nodes of a query hold.
    // The tiles partition_ept walked answer without reading the hierarchy again
    auto index = ept_indexes.find(files[i].string());
    if (h.signature == "EPTF" && index != ept_indexes.end() && index->second &&
        index->second->covers(qxmin - buffer, qymin - buffer, qxmax + buffer, qymax + buffer))
    {
      for (const auto& t : index->second->tiles)
      {
        if (t.xmax < qxmin - buffer || t.xmin > qxmax + buffer || t.ymax < qymin - buffer || t.ymin > qymax + buffer) continue;
        density_nodes.push_back({t.xmin, t.ymin, t.xmax, t.ymax, (size_t)t.point_count});
        npoints += (double)t.point_count;
      }
      continue;
    }

    auto ept = ept_readers.find(files[i].string());
    if (h.signature == "EPTF" && ept != ept_readers.end())
    {
      try
      {
        EPTio* ept_reader = ept->second.get();
        ept_reader->query(files[i].string(), qxmin, qymin, qxmax, qymax, buffer, false, {});
        for (const auto& n : ept_reader->get_queried_nodes())
          density_nodes.push_back({n.xmin, n.ymin, n.xmax, n.ymax, n.npoints});
        npoints += ept_reader->get_queried_points();
        continue;
      }
      catch (const std::exception&)
      {
        // fall back on the header
      }
    }

    // Elsewhere the points of a file are assumed to spread evenly over its bounding box
    density_nodes.push_back({h.min_x, h.min_y, h.max_x, h.max_y, (size_t)h.number_of_point_records});

    double area = (h.max_x - h.min_x) * (h.max_y - h.min_y);
    double ox = MIN(qxmax, h.max_x) - MAX(qxmin, h.min_x);
    double oy = MIN(qymax, h.max_y) - MAX(qymin, h.min_y);
    if (area > 0 && ox > 0 && oy > 0) npoints += (double)h.number_of_point_records * (ox*oy) / area;
  }

  return (size_t)npoints;
}

size_t FileCollection::count_points(double qxmin, double qymin, double qxmax, double qymax) const
{
  // Counting a straddling node whole would make a clipped border tile the densest thing around
  double npoints = 0;
  for (const auto& n : density_nodes)
  {
    double area = (n.xmax - n.xmin)*(n.ymax - n.ymin);
    if (area <= 0) continue;

    double ox = MIN(qxmax, n.xmax) - MAX(qxmin, n.xmin);
    double oy = MIN(qymax, n.ymax) - MAX(qymin, n.ymin);
    if (ox <= 0 || oy <= 0) continue;

    npoints += (double)n.npoints * (ox*oy) / area;
  }

  return (size_t)npoints;
}

double FileCollection::peak_density(const Shape* query, double side) const
{
  std::vector<Shape*> tiles;
  tile_extent(query->xmin(), query->ymin(), query->xmax(), query->ymax(), side, tiles);

  double peak = 0;
  for (const auto t : tiles)
  {
    // A tile holds what it reads, its own extent grown by the buffer
    double rxmin = t->xmin() - buffer;
    double rymin = t->ymin() - buffer;
    double rxmax = t->xmax() + buffer;
    double rymax = t->ymax() + buffer;
    double area = (rxmax - rxmin)*(rymax - rymin);

    if (area > 0)
    {
      double density = (double)count_points(rxmin, rymin, rxmax, rymax)/area;
      if (density > peak) peak = density;
    }

    delete t;
  }

  return peak;
}

bool FileCollection::set_auto_chunk(double budget_bytes, double bytes_per_point, double bytes_per_area)
{
  // An independent file is one job whatever it weighs: tiles are queries, and a query reads
  // every file it overlaps. execute() does not ask for it; this holds if the sizing ever tiles
  // a collection that has no query
  if (independent_files) return true; // # nocov

  if (chunk_size > 0 || budget_bytes <= 0 || queries.empty()) return true;

  std::vector<QueryRecord> replacement;
  bool tiled = false;

  // The tiles of a query keep its ownership: those of an octree cell of partition_ept own their
  // points on a seam once, like the cell itself
  auto push = [&replacement](Shape* shape, const QueryRecord& from)
  {
    QueryRecord r;
    r.shape.reset(shape);
    r.strict_clip = from.strict_clip;
    r.owner_xmax = from.owner_xmax;
    r.owner_ymax = from.owner_ymax;
    r.part_of = from.part_of;
    r.part_of_area = from.part_of_area;
    replacement.push_back(std::move(r));
  };

  for (const auto& rec : queries)
  {
    const Shape* q = rec.shape.get();

    // A circle carries its shape to the point filter. Rectangles would read the corners it excludes
    if (q->type() != ShapeType::RECTANGLE)
    {
      push(new Rectangle(q->xmin(), q->ymin(), q->xmax(), q->ymax()), rec);
      continue;
    }

    // A query outside the collection reads nothing, even when its buffer reaches a file. An EPT
    // hierarchy counts the points of that buffer: sized on them the query could be tiled, and no
    // tile fits outside the collection. It is kept whole for get_chunk_with_query() to report it
    if (q->xmin() > xmax || q->xmax() < xmin || q->ymin() > ymax || q->ymax() < ymin)
    {
      push(new Rectangle(q->xmin(), q->ymin(), q->xmax(), q->ymax()), rec);
      continue;
    }

    double width  = q->xmax() - q->xmin();
    double height = q->ymax() - q->ymin();
    double area = width*height;
    size_t npoints = estimate_points(q->xmin(), q->ymin(), q->xmax(), q->ymax());

    if (area <= 0 || npoints == 0)
    {
      push(new Rectangle(q->xmin(), q->ymin(), q->xmax(), q->ymax()), rec);
      continue;
    }

    double density = (double)npoints/area;
    double cost = bytes_per_m2(density, bytes_per_point, bytes_per_area);

    if (cost <= 0)
    {
      push(new Rectangle(q->xmin(), q->ymin(), q->xmax(), q->ymax()), rec);
      continue;
    }

    // A chunk is measured on what it reads, its own extent plus the buffer
    if ((width + 2*buffer)*(height + 2*buffer) <= budget_bytes/cost)
    {
      push(new Rectangle(q->xmin(), q->ymin(), q->xmax(), q->ymax()), rec);
      continue;
    }

    double side = std::sqrt(budget_bytes/cost) - 2*buffer;

    // An average density hides the tiles denser than it, and one tile over budget ends the run.
    // The side only ever decreases, so this settles
    for (int pass = 0 ; pass < AUTO_CHUNK_PASSES && side > 2*buffer ; pass++)
    {
      double peak = peak_density(q, side);
      if (peak <= density) break;

      double shrunk = std::sqrt(budget_bytes/bytes_per_m2(peak, bytes_per_point, bytes_per_area)) - 2*buffer;
      if (shrunk >= side) break;

      side = shrunk;
      density = peak;
      cost = bytes_per_m2(density, bytes_per_point, bytes_per_area);
    }

    // Past this a chunk reads four times the points it owns, so the budget gives way to the buffer
    if (side < 2*buffer)
    {
      side = 2*buffer;
      double held = cost*(side + 2*buffer)*(side + 2*buffer);
      warning("Chunks of %.0lf m hold %.0lf MB, more than the %.0lf MB they can afford. Reduce the buffer, the number of concurrent files, or the resolution.\n", side, held/1e6, budget_bytes/1e6);
    }

    std::vector<Shape*> tiles;
    tile_extent(q->xmin(), q->ymin(), q->xmax(), q->ymax(), side, tiles);
    for (auto t : tiles) push(t, rec);

    if (tiles.size() > 1) tiled = true;
  }

  if (!tiled) return true;

  queries.swap(replacement);

  return true;
}

// Deep-copies a Shape* by dispatching on its type. Used by the
// exception-safe rebuild in partition_ept. Returns unique_ptr so the
// clone is freed if any push_back throws bad_alloc at the call site.
static std::unique_ptr<Shape> clone_shape(const Shape* s)
{
  switch (s->type()) {
    case ShapeType::RECTANGLE:
      return std::unique_ptr<Shape>(
          new Rectangle(s->xmin(), s->ymin(), s->xmax(), s->ymax()));
    case ShapeType::CIRCLE: {
      const Circle* c = static_cast<const Circle*>(s);
      return std::unique_ptr<Shape>(new Circle(c->center.x, c->center.y, c->radius));
    }
    default:
      throw std::runtime_error("clone_shape: unsupported Shape type");
  }
}

int FileCollection::ept_pick_depth_for_aois(
    double cube_xmin, double cube_ymin, double cube_size,
    int max_tile_depth, int target_partitions,
    const std::vector<std::array<double, 4>>& aoi_bboxes)
{
  // Iterate octree depth `d` upward; at each `d` count the integer
  // cells covered by the union of AOI bboxes. Stop at the smallest
  // `d` whose total cell count meets target_partitions, capped at
  // min(16, max_tile_depth). Monotone in `d` so at most 17 steps.
  //
  // The previous heuristic used an area ratio
  //   d = ceil(0.5 * log2(target * cube_area / aoi_area))
  // which was correct for square AOIs but undercounted long-thin
  // ones: a 280 m × 5 m strip in a 285 m cube has tiny area but
  // already spans the cube in x.
  const int cap = (max_tile_depth < 16 ? max_tile_depth : 16);
  if (cap <= 0 || target_partitions <= 0) return 0;

  auto cells_at = [&](int dd) -> int64_t {
    const double cell = cube_size / (double)(int64_t{1} << dd);
    int64_t total = 0;
    for (const auto& a : aoi_bboxes) {
      int64_t cx_lo = (int64_t)std::floor((a[0] - cube_xmin) / cell);
      int64_t cx_hi = (int64_t)std::ceil ((a[2] - cube_xmin) / cell);
      int64_t cy_lo = (int64_t)std::floor((a[1] - cube_ymin) / cell);
      int64_t cy_hi = (int64_t)std::ceil ((a[3] - cube_ymin) / cell);
      total += (cx_hi - cx_lo) * (cy_hi - cy_lo);
    }
    return total;
  };

  int d = 0;
  while (d < cap && cells_at(d) < (int64_t)target_partitions) d++;
  return d;
}

bool FileCollection::partition_ept(int target_partitions)
{
  // The cells come from the octree of one endpoint. Several endpoints have no common octree: a
  // chunk reads all those it overlaps, and they keep the chunks of their queries or of the
  // memory budget (set_auto_chunk)
  if (files.size() != 1 || get_format() != EPTFILE) return true;
  if (target_partitions <= 0) return true;

  // A chunk size cuts the endpoint as the user asked. An independent endpoint is one job, like an
  // independent file: it is never split, neither on the memory (set_auto_chunk) nor into cells
  if (keeps_ept_chunks(chunk_size, independent_files)) return true;

  auto found = ept_indexes.find(files[0].string());
  if (found == ept_indexes.end() || !found->second) return true;
  EPTio::HierarchyIndex* ept_index = found->second.get();

  const bool had_queries = !queries.empty();

  // Pre-extract AOI rectangles so the hierarchy walk can prune subtrees that
  // sit entirely outside the AOI. Without this, a continent-scale EPT (e.g.
  // 80B-point USGS Sierra Nevada) does a full breadth-first hierarchy
  // enumeration before partitioning, which dominates startup. The same
  // bboxes are recomputed inside the with-queries path below for the
  // AoiBbox struct used by partition logic — kept local to avoid churning
  // that block.
  std::vector<std::array<double, 4>> walk_aoi_bboxes;
  std::vector<std::array<double, 4>> aoi_tiles_bboxes;
  if (had_queries) {
    const double cxmin0 = ept_index->conf_bounds[0];
    const double cymin0 = ept_index->conf_bounds[1];
    const double cxmax0 = ept_index->conf_bounds[3];
    const double cymax0 = ept_index->conf_bounds[4];
    walk_aoi_bboxes.reserve(queries.size());
    for (const auto& qr : queries) {
      const Shape* q = qr.shape.get();
      if (q->type() != ShapeType::RECTANGLE) continue;
      const double bxmin = std::max(q->xmin(), cxmin0);
      const double bymin = std::max(q->ymin(), cymin0);
      const double bxmax = std::min(q->xmax(), cxmax0);
      const double bymax = std::min(q->ymax(), cymax0);
      if (bxmin >= bxmax || bymin >= bymax) continue;
      walk_aoi_bboxes.push_back({bxmin, bymin, bxmax, bymax});
    }

    // The tiles kept for the AOI also serve the memory estimate of each sub-query and the readers,
    // which read the sub-query grown by the buffer: the walk covers the buffer too. The cells are
    // still chosen from the tiles inside the AOI itself (see the occupancy below)
    aoi_tiles_bboxes = walk_aoi_bboxes;
    const double grow = buffer + 1e-6 * (ept_index->cube_bounds[3] - ept_index->cube_bounds[0]);
    for (auto& a : walk_aoi_bboxes) { a[0] -= grow; a[1] -= grow; a[2] += grow; a[3] += grow; }

    // No rectangle overlaps the data (circles only, or disjoint rectangles):
    // there is nothing to partition. Return before ensure_tiles(), which
    // would otherwise walk the whole hierarchy unpruned. The readers then
    // run their own per-chunk walks, pruned by each query's bbox.
    if (walk_aoi_bboxes.empty()) return true;
  }

  // Hierarchy walk; with-queries fallback diverges from no-queries fallback.
  // The AOI filter is empty for the no-queries path (full walk, cacheable).
  try { ept_index->ensure_tiles(walk_aoi_bboxes); }
  catch (const std::exception& e) {
    if (had_queries) {
      warning("EPT hierarchy unavailable (%s); AOI partitioning skipped\n", e.what());
      return true;
    }
    warning("EPT hierarchy walk failed (%s); falling back to grid chunking\n", e.what());
    double dx = ept_index->conf_bounds[3] - ept_index->conf_bounds[0];
    double dy = ept_index->conf_bounds[4] - ept_index->conf_bounds[1];
    double size = std::sqrt((dx * dy) / (double)target_partitions);
    return set_chunk_size(size, true);
  }

  if (ept_index->tiles.empty()) {
    if (had_queries) {
      warning("EPT hierarchy yielded no tiles; AOI partitioning skipped\n");
      return true;
    }
    warning("EPT hierarchy yielded no tiles; falling back to grid chunking\n");
    double dx = ept_index->conf_bounds[3] - ept_index->conf_bounds[0];
    double dy = ept_index->conf_bounds[4] - ept_index->conf_bounds[1];
    double size = std::sqrt((dx * dy) / (double)target_partitions);
    return set_chunk_size(size, true);
  }

  // ---- No-queries path: today's behavior, byte-for-byte ----
  if (!had_queries) {
    // Cap d at 16 (EPT hard depth limit) before evaluating the shift
    // so huge target_partitions values cannot trigger UB.
    int d = 0;
    while (d < 16 && (1 << (2 * d)) < target_partitions) d++;
    int max_tile_depth = 0;
    for (const auto& t : ept_index->tiles)
      if (t.key.d > max_tile_depth) max_tile_depth = t.key.d;
    if (d > max_tile_depth) d = max_tile_depth;

    const double cube_size = ept_index->cube_bounds[3] - ept_index->cube_bounds[0];
    const double cell_size = cube_size / (double)(1 << d);
    const int grid_n = 1 << d;

    std::vector<int64_t> cell_points((size_t)grid_n * grid_n, 0);
    for (const auto& t : ept_index->tiles) {
      if (t.key.d >= d) {
        int shift = t.key.d - d;
        int cx = t.key.x >> shift;
        int cy = t.key.y >> shift;
        if (cx < 0 || cx >= grid_n || cy < 0 || cy >= grid_n) continue;
        cell_points[(size_t)cy * grid_n + cx] += t.point_count;
      } else {
        int span = 1 << (d - t.key.d);
        int cx0 = t.key.x * span;
        int cy0 = t.key.y * span;
        for (int iy = 0; iy < span; ++iy)
          for (int ix = 0; ix < span; ++ix) {
            int cx = cx0 + ix;
            int cy = cy0 + iy;
            if (cx < 0 || cx >= grid_n || cy < 0 || cy >= grid_n) continue;
            cell_points[(size_t)cy * grid_n + cx] += t.point_count;
          }
      }
    }

    const double cxmin = ept_index->conf_bounds[0];
    const double cymin = ept_index->conf_bounds[1];
    const double cxmax = ept_index->conf_bounds[3];
    const double cymax = ept_index->conf_bounds[4];

    int emitted = 0;
    for (int cy = 0; cy < grid_n; ++cy) {
      for (int cx = 0; cx < grid_n; ++cx) {
        if (cell_points[(size_t)cy * grid_n + cx] == 0) continue;
        double cxmin_c = ept_index->cube_bounds[0] + cx * cell_size;
        double cymin_c = ept_index->cube_bounds[1] + cy * cell_size;
        double cxmax_c = cxmin_c + cell_size;
        double cymax_c = cymin_c + cell_size;
        if (cxmin_c < cxmin) cxmin_c = cxmin;
        if (cymin_c < cymin) cymin_c = cymin;
        if (cxmax_c > cxmax) cxmax_c = cxmax;
        if (cymax_c > cymax) cymax_c = cymax;
        if (cxmin_c >= cxmax_c || cymin_c >= cymax_c) continue;
        if (aoi != nullptr && !aoi->intersects(cxmin_c, cymin_c, cxmax_c, cymax_c)) continue;
        add_query(cxmin_c, cymin_c, cxmax_c, cymax_c, true);
        // A part of the one chunk the endpoint would have been, see get_chunk_regular()
        queries.back().part_of = 0;
        queries.back().part_of_area = (cxmax - cxmin) * (cymax - cymin);
        emitted++;
      }
    }
    if (emitted == 0) {
      warning("EPT partitioning produced no chunks after conforming clamp; falling back to grid chunking\n");
      double dx = ept_index->conf_bounds[3] - ept_index->conf_bounds[0];
      double dy = ept_index->conf_bounds[4] - ept_index->conf_bounds[1];
      double size = std::sqrt((dx * dy) / (double)target_partitions);
      return set_chunk_size(size, true);
    }
    return true;
  }

  // ---- With-queries path ----

  // Compute clamped AOI bbox per rect query and aggregate area.
  struct AoiBbox { double xmin, ymin, xmax, ymax; bool partitionable; };
  std::vector<AoiBbox> aoi_bboxes(queries.size(),
      AoiBbox{0, 0, 0, 0, false});

  const double cxmin = ept_index->conf_bounds[0];
  const double cymin = ept_index->conf_bounds[1];
  const double cxmax = ept_index->conf_bounds[3];
  const double cymax = ept_index->conf_bounds[4];

  bool any_partitionable = false;
  for (size_t i = 0; i < queries.size(); ++i) {
    const Shape* q = queries[i].shape.get();
    if (q->type() != ShapeType::RECTANGLE) continue;
    double bxmin = std::max(q->xmin(), cxmin);
    double bymin = std::max(q->ymin(), cymin);
    double bxmax = std::min(q->xmax(), cxmax);
    double bymax = std::min(q->ymax(), cymax);
    if (bxmin >= bxmax || bymin >= bymax) continue;  // disjoint → passthrough
    aoi_bboxes[i] = {bxmin, bymin, bxmax, bymax, true};
    any_partitionable = true;
  }

  if (!any_partitionable) return true;  // nothing partitionable; leave queries unchanged

  // Depth selection — see ept_pick_depth_for_aois for the rationale.
  // The previous area-ratio heuristic undercounted long-thin AOIs;
  // the cell-count iteration is what we want.
  const double cube_size = ept_index->cube_bounds[3] - ept_index->cube_bounds[0];
  int max_tile_depth = 0;
  for (const auto& t : ept_index->tiles)
    if (t.key.d > max_tile_depth) max_tile_depth = t.key.d;

  std::vector<std::array<double, 4>> aoi_arrays;
  aoi_arrays.reserve(aoi_bboxes.size());
  for (const auto& a : aoi_bboxes) {
    if (!a.partitionable) continue;
    aoi_arrays.push_back({a.xmin, a.ymin, a.xmax, a.ymax});
  }
  const int d = ept_pick_depth_for_aois(
      ept_index->cube_bounds[0], ept_index->cube_bounds[1], cube_size,
      max_tile_depth, target_partitions, aoi_arrays);

  const double cell_size = cube_size / (double)(1 << d);
  const int grid_n = 1 << d;

  // Per-AOI cell range and union range. The cell-occupancy map is
  // restricted to the union — memory and walk time scale with the AOI
  // footprint, not with grid_n^2. (A naive 2^d × 2^d int64_t map would
  // be ~32 GiB at d=16; here it's bounded by the union of AOI cell
  // ranges, which is at most O(target_partitions) cells for a
  // well-chosen depth.)
  struct AoiCellRange { int cx_lo, cx_hi, cy_lo, cy_hi; };
  std::vector<AoiCellRange> aoi_ranges(queries.size(),
      AoiCellRange{0, 0, 0, 0});
  int u_cx_lo = grid_n, u_cy_lo = grid_n;
  int u_cx_hi = 0,      u_cy_hi = 0;
  for (size_t i = 0; i < queries.size(); ++i) {
    if (!aoi_bboxes[i].partitionable) continue;
    const AoiBbox& a = aoi_bboxes[i];
    int cx_lo = (int)std::floor((a.xmin - ept_index->cube_bounds[0]) / cell_size);
    int cx_hi = (int)std::ceil ((a.xmax - ept_index->cube_bounds[0]) / cell_size);
    int cy_lo = (int)std::floor((a.ymin - ept_index->cube_bounds[1]) / cell_size);
    int cy_hi = (int)std::ceil ((a.ymax - ept_index->cube_bounds[1]) / cell_size);
    if (cx_lo < 0) cx_lo = 0;
    if (cy_lo < 0) cy_lo = 0;
    if (cx_hi > grid_n) cx_hi = grid_n;
    if (cy_hi > grid_n) cy_hi = grid_n;
    aoi_ranges[i] = {cx_lo, cx_hi, cy_lo, cy_hi};
    if (cx_lo < u_cx_lo) u_cx_lo = cx_lo;
    if (cy_lo < u_cy_lo) u_cy_lo = cy_lo;
    if (cx_hi > u_cx_hi) u_cx_hi = cx_hi;
    if (cy_hi > u_cy_hi) u_cy_hi = cy_hi;
  }

  // Sparse occupancy keyed by cy * grid_n + cx. Storing the cell as a
  // single uint64 keeps memory proportional to the number of occupied
  // cells inside the AOI union, never to grid_n^2.
  const uint64_t G = (uint64_t)grid_n;
  std::unordered_set<uint64_t> occupied;
  auto tile_in_aoi = [&](const EPTio::TileEntry& t) {
    for (const auto& a : aoi_tiles_bboxes) {
      if (t.xmax <= a[0] || t.xmin >= a[2]) continue;
      if (t.ymax <= a[1] || t.ymin >= a[3]) continue;
      return true;
    }
    return false;
  };
  for (const auto& t : ept_index->tiles) {
    if (!tile_in_aoi(t)) continue;
    if (t.key.d >= d) {
      int shift = t.key.d - d;
      int cx = t.key.x >> shift;
      int cy = t.key.y >> shift;
      if (cx < u_cx_lo || cx >= u_cx_hi || cy < u_cy_lo || cy >= u_cy_hi) continue;
      occupied.insert((uint64_t)cy * G + (uint64_t)cx);
    } else {
      int span = 1 << (d - t.key.d);
      int cx0 = t.key.x * span;
      int cy0 = t.key.y * span;
      // Pre-clip the splat range to the AOI union. Without this, a
      // shallow tile at depth 0 in a deep grid would iterate up to
      // 4^d cells per tile.
      int ix0 = std::max(0, u_cx_lo - cx0);
      int iy0 = std::max(0, u_cy_lo - cy0);
      int ix1 = std::min(span, u_cx_hi - cx0);
      int iy1 = std::min(span, u_cy_hi - cy0);
      for (int iy = iy0; iy < iy1; ++iy) {
        for (int ix = ix0; ix < ix1; ++ix) {
          int cx = cx0 + ix;
          int cy = cy0 + iy;
          if (cx < 0 || cx >= grid_n || cy < 0 || cy >= grid_n) continue;
          occupied.insert((uint64_t)cy * G + (uint64_t)cx);
        }
      }
    }
  }

  // Build replacement off-side. Each QueryRecord owns its shape via
  // unique_ptr, so if any push_back throws bad_alloc the in-flight
  // records are freed cleanly and the live queries vector is untouched.
  std::vector<QueryRecord> replacement;

  auto push_passthrough = [&](size_t i) {
    QueryRecord r;
    r.shape       = clone_shape(queries[i].shape.get());
    r.strict_clip = queries[i].strict_clip;
    r.owner_xmax  = queries[i].owner_xmax;
    r.owner_ymax  = queries[i].owner_ymax;
    r.part_of      = queries[i].part_of;
    r.part_of_area = queries[i].part_of_area;
    replacement.push_back(std::move(r));
  };

  for (size_t i = 0; i < queries.size(); ++i) {
    if (!aoi_bboxes[i].partitionable) { push_passthrough(i); continue; }

    const AoiBbox&     a = aoi_bboxes[i];
    const AoiCellRange r = aoi_ranges[i];

    int emitted_for_this = 0;
    for (int cy = r.cy_lo; cy < r.cy_hi; ++cy) {
      for (int cx = r.cx_lo; cx < r.cx_hi; ++cx) {
        if (occupied.count((uint64_t)cy * G + (uint64_t)cx) == 0) continue;
        double cell_xmin = ept_index->cube_bounds[0] + cx * cell_size;
        double cell_ymin = ept_index->cube_bounds[1] + cy * cell_size;
        double cell_xmax = cell_xmin + cell_size;
        double cell_ymax = cell_ymin + cell_size;
        double sxmin = std::max(cell_xmin, a.xmin);
        double symin = std::max(cell_ymin, a.ymin);
        double sxmax = std::min(cell_xmax, a.xmax);
        double symax = std::min(cell_ymax, a.ymax);
        if (sxmin >= sxmax || symin >= symax) continue;
        // A cell of the polygons' bounding box that misses the polygons would be an empty chunk
        if (aoi != nullptr && !aoi->intersects(sxmin, symin, sxmax, symax)) continue;
        QueryRecord sub;
        sub.shape       = std::unique_ptr<Shape>(new Rectangle(sxmin, symin, sxmax, symax));
        sub.strict_clip = true;
        sub.owner_xmax  = a.xmax;  // CLAMPED AOI xmax, NOT query.xmax()
        sub.owner_ymax  = a.ymax;
        // A part of query i, whose chunk has the clamped extent, see get_chunk_with_query()
        sub.part_of      = (int)i;
        sub.part_of_area = (a.xmax - a.xmin) * (a.ymax - a.ymin);
        replacement.push_back(std::move(sub));
        emitted_for_this++;
      }
    }
    if (emitted_for_this == 0) push_passthrough(i);
  }

  // Atomic commit: vector::swap is noexcept; the old QueryRecords (and
  // their unique_ptr shapes) are destroyed when `replacement` exits scope.
  queries.swap(replacement);
  return true;
}

bool FileCollection::get_chunk(int i, Chunk& chunk) const
{
  if (inspection && !has_complete_bounds())
  {
    last_error = "Cannot plan chunks without complete input bounds";
    return false;
  }

  if (i < 0 || i > get_number_chunks() || (inspection && i == get_number_chunks()))
  {
    last_error = "chunk request out of bounds"; // # nocov
    return false; // # nocov
  }

  if (inspection)
  {
    const Shape* query = queries.empty() ? nullptr : queries[i].shape.get();
    const double minx = query ? query->xmin() : headers[i].min_x;
    const double miny = query ? query->ymin() : headers[i].min_y;
    const double maxx = query ? query->xmax() : headers[i].max_x;
    const double maxy = query ? query->ymax() : headers[i].max_y;
    if (!std::isfinite(buffer) || buffer < 0 ||
        !std::isfinite(minx - buffer) || !std::isfinite(miny - buffer) ||
        !std::isfinite(maxx + buffer) || !std::isfinite(maxy + buffer) ||
        (query && (!std::isfinite(query->centroid().x) ||
                   !std::isfinite(query->centroid().y))))
    {
      last_error = "Invalid inspection chunk: buffer and expanded query bounds must be finite";
      return false;
    }
  }

  bool success = false;

  if (queries.size() == 0)
  {
    success = get_chunk_regular(i, chunk);
    chunk.process = !noprocess[i];
  }
  else
  {
    success = get_chunk_with_query(i, chunk);
    chunk.process = true;
  }

  // The area of interest does not drive the chunking. It clips every chunk and rules out those it
  // does not reach. Those remain available to buffer their neighbours
  if (aoi != nullptr)
  {
    chunk.aoi = aoi;
    if (!aoi->intersects(chunk.xmin, chunk.ymin, chunk.xmax, chunk.ymax)) chunk.process = false;
  }

  chunk.id = i;

  return success;
}

const std::vector<std::filesystem::path>& FileCollection::get_files() const
{
  return files;
}

bool FileCollection::has_complete_bounds() const
{
  if (headers.empty()) return false;
  for (const Header& header : headers)
  {
    if (!std::isfinite(header.min_x) || !std::isfinite(header.min_y) ||
        !std::isfinite(header.max_x) || !std::isfinite(header.max_y) ||
        header.min_x > header.max_x || header.min_y > header.max_y)
      return false;
  }
  return true;
}

PathType FileCollection::get_format() const
{
  const std::string& signature = headers[0].signature;

  for (const auto& h : headers)
    if (h.signature != signature) return MIXEDFILE;

  if (signature == "LASF")
    return LASFILE;
  else if (signature == "PCDF")
    return PCDFILE;
  else if (signature == "EPTF")
    return EPTFILE;
  else if (signature == "data.frame")
    return DATAFRAME;
  else if (signature == "xptr")
    return XPTR;
  else
    return UNKNOWNFILE;
}

std::string FileCollection::chunk_name(const std::string& file)
{
  if (is_remote_path(file)) return filename_from_url(file);
  return std::filesystem::path(file).stem().string();
}

bool FileCollection::get_chunk_regular(int i, Chunk& chunk) const
{
  chunk.clear();

  chunk.catalog_xmax = xmax;
  chunk.catalog_ymax = ymax;

  const Header& h = headers[i];

  chunk.xmin = h.min_x;
  chunk.ymin = h.min_y;
  chunk.xmax = h.max_x;
  chunk.ymax = h.max_y;

  if (!use_dataframe)
  {
    std::string filepath = files[i].string();
    chunk.main_files.push_back(filepath);
    chunk.name = chunk_name(filepath);
  }
  else
  {
    chunk.main_files.push_back("data.frame");
    chunk.name = "data.frame";
  }

  // We are working with an R data.frame: there is no file and especially
  // no neighbouring files. We can exit now.
  if (use_dataframe)
  {
    return true;
  }

  chunk.buffer = buffer;
  chunk.crs = h.crs;

  // An independent file job must never load points from another acquisition. It still
  // carries the CRS of its own file: that is what transform_crs reprojects it from.
  if (independent_files)
  {
    return true;
  }

  // Perform a query to find the files that encompass the buffered region
  const Rectangle& b = file_index.get(i);
  std::vector<int> indexes = file_index.get_overlaps(b.xmin() - buffer, b.ymin() - buffer, b.xmax() + buffer, b.ymax() + buffer);
  for (auto index : indexes)
  {
    std::string file = files[index].string();
    if (chunk.main_files[0] != file)
    {
      // A neighbour in another CRS cannot be merged with the main file in a single read
      if (!(headers[index].crs == h.crs)) continue;
      chunk.neighbour_files.push_back(file);
    }
  }

  return true;
}

bool FileCollection::get_chunk_with_query(int i, Chunk& chunk) const
{
  chunk.clear();

  // Some shape are provided. We are performing queries i.e not processing the entire collection file by file
  const QueryRecord& rec = queries[i];
  const Shape* q = rec.shape.get();
  double minx = q->xmin();
  double miny = q->ymin();
  double maxx = q->xmax();
  double maxy = q->ymax();
  double centerx = q->centroid().x;
  double centery = q->centroid().y;
  double epsilon = 1e-8;

  // Search if there is a match
  std::vector<int> indexes = file_index.get_overlaps(minx - buffer, miny - buffer,  maxx + buffer, maxy + buffer);
  // A buffer can overlap a file even when the query itself is entirely outside
  // the collection. Clipping that query would produce inverted chunk bounds.
  bool outside = minx > xmax || maxx < xmin || miny > ymax || maxy < ymin;
  if (indexes.empty() || outside)
  {
    // There is no match, create a placeholder that won't be read
    chunk.clear();
    char buff[128];
    snprintf(buff, sizeof(buff), "cannot find any file in [%.1lf, %.1lf, %.1lf, %.1lf]\n", minx, miny,  maxx, maxy);
    warning(buff);
    return true;
  }
  else
  {
    // There is a match we can update the chunk
    chunk.xmin = minx;
    chunk.ymin = miny;
    chunk.xmax = maxx;
    chunk.ymax = maxy;
  }

  if (chunk.xmin < xmin) chunk.xmin = xmin;
  if (chunk.xmax > xmax) chunk.xmax = xmax;
  if (chunk.ymin < ymin) chunk.ymin = ymin;
  if (chunk.ymax > ymax) chunk.ymax = ymax;
  chunk.is_query = true;
  chunk.buffer = buffer;
  chunk.catalog_xmax = xmax;
  chunk.catalog_ymax = ymax;
  if (!std::isnan(rec.owner_xmax)) chunk.catalog_xmax = rec.owner_xmax;
  if (!std::isnan(rec.owner_ymax)) chunk.catalog_ymax = rec.owner_ymax;
  chunk.shape = q->type();
  chunk.strict_clip = rec.strict_clip;
  chunk.part_of = rec.part_of;
  chunk.part_of_area = rec.part_of_area;

  // The query's own rectangle, taken before the clamp above: a circle or a polygon reaching past the
  // files would otherwise be read and clipped as a smaller, shifted one
  chunk.qxmin = minx;
  chunk.qymin = miny;
  chunk.qxmax = maxx;
  chunk.qymax = maxy;

  // With an R data.frame there is no file and thus no neighboring files. We can exit.
  if (use_dataframe)
  {
    chunk.main_files.push_back("data.frame");
    chunk.name = "data.frame";
    return true;
  }

  // We are working with a single file there is no neighboring files. We can exit.
  if (get_number_files() == 1)
  {
    chunk.main_files.push_back(files[0].string());
    chunk.name = files[0].stem().string() + "_" + std::to_string(i);
    chunk.crs = headers[0].crs;
    return true;
  }

  // There are likely multiple files that intersect the query. If there is only one it is easy. We can exit.
  if (indexes.size() == 1)
  {
    int index = indexes[0];
    chunk.main_files.push_back(files[index].string());
    chunk.name = files[index].stem().string() + "_" + std::to_string(i);
    chunk.crs = headers[index].crs;
  }
  else
  {
    // There are multiple files. All the files are part of the main
    chunk.crs = headers[indexes[0]].crs;
    for (auto index : indexes)
    {
      // The files of a query are merged in a single read. Points of two CRS cannot be mixed
      if (!(headers[index].crs == chunk.crs))
      {
        last_error = "the query at [" + std::to_string(minx) + ", " + std::to_string(miny) + ", " + std::to_string(maxx) + ", " + std::to_string(maxy) + "] spans files with different CRS";
        return false;
      }

      chunk.main_files.push_back(files[index].string());
      if (chunk.name.empty()) chunk.name = files[index].stem().string() + "_" + std::to_string(i);
    }
  }

  // The query is expressed in the CRS of the collection, harmonized from the first file. A
  // matched file in another CRS would need that query reprojected before reading, which is
  // not supported yet: refuse rather than read the wrong location.
  if (crs.is_valid() && chunk.crs.is_valid() && !(chunk.crs == crs))
  {
    last_error = "the query at [" + std::to_string(minx) + ", " + std::to_string(miny) + ", " + std::to_string(maxx) + ", " + std::to_string(maxy) + "] targets a file whose CRS differs from the collection's";
    return false;
  }

  // We search the file that contains the centroid of the query to assign a name to the query
  // If we can't find it we have already assigned a name anyway.
  indexes = file_index.get_overlaps(centerx - epsilon, centery - epsilon,  centerx + epsilon, centery + epsilon);
  if (!indexes.empty())
  {
    int index = indexes[0];
    chunk.name = files[index].stem().string() + "_" + std::to_string(i);
  }

  // We perform a query again with buffered shape to get the other files in the buffer
  if (chunk.buffer > 0)
  {
    indexes = file_index.get_overlaps(minx - buffer, miny - buffer, maxx + buffer, maxy + buffer);
    for (auto index : indexes)
    {
      std::string file = files[index].string();

      // A neighbour in another CRS cannot be merged with the main file in a single read
      if (!(headers[index].crs == chunk.crs)) continue;

      // if the file is not part of the main files
      auto it = std::find(chunk.main_files.begin(), chunk.main_files.end(), file);
      if (it != chunk.main_files.end())
      {
        chunk.neighbour_files.push_back(file);
      }
    }
  }

  return true;
}

bool FileCollection::check_spatial_index()
{
  bool multi_files = get_number_files() > 1;
  bool use_buffer = get_buffer() > 0;
  bool no_index = get_number_indexed_files() != get_number_files();
  bool has_queries = queries.size() > 1;
  return !((multi_files && use_buffer && no_index) || (has_queries && no_index));
}

int FileCollection::get_number_chunks() const
{
  return (queries.size() == 0) ? get_number_files() : queries.size();
}

int FileCollection::get_number_files() const
{
  return files.size();
}

std::vector<CRS> FileCollection::get_crs_list() const
{
  std::vector<CRS> list;
  for (const auto& h : headers)
  {
    if (std::find(list.begin(), list.end(), h.crs) == list.end()) list.push_back(h.crs);
  }
  return list;
}

int FileCollection::get_number_indexed_files() const
{
  int count = std::count_if(headers.begin(), headers.end(), [](const Header& h) { return h.spatial_index; });
  return count;
}

void FileCollection::set_all_indexed()
{
  for (Header& h : headers) h.spatial_index = true;
}

void FileCollection::clear()
{
  xmin = std::numeric_limits<double>::max();
  ymin = std::numeric_limits<double>::max();
  zmin = std::numeric_limits<double>::max();
  xmax = -std::numeric_limits<double>::max();
  ymax = -std::numeric_limits<double>::max();
  zmax = -std::numeric_limits<double>::max();
  last_error.clear();

  use_dataframe = true;
  use_vpc = false;

  buffer = 0;
  chunk_size = 0;
  independent_files = false;

  headers.clear();
  noprocess.clear();
  files.clear();
  discarded_files.clear();

  queries.clear();  // unique_ptr in QueryRecord frees the shapes
}

bool FileCollection::file_exists(std::string& file)
{
  auto it = std::find(files.begin(), files.end(), file);
  return it != files.end();
}

PathType FileCollection::parse_path(const std::string& path)
{
  // Check for EPT endpoint (remote or local ept.json)
  if (is_remote_path(path))
  {
    std::string url_path = path.substr(0, path.find('?'));
    if (is_ept_endpoint(path))
      return PathType::REMOTEEPTFILE;

    // Validate remote file has a LAS/LAZ extension
    std::string lower_path = url_path;
    std::transform(lower_path.begin(), lower_path.end(), lower_path.begin(), ::tolower);
    if (lower_path.size() >= 4)
    {
      std::string ext = lower_path.substr(lower_path.size() - 4);
      if (ext == ".las" || ext == ".laz")
        return PathType::REMOTELASFILE;
    }

    return PathType::OTHERFILE;
  }

  std::filesystem::path file_path(path);

  if (std::filesystem::exists(file_path))
  {
    if (std::filesystem::is_regular_file(file_path))
    {
      // Check for local EPT endpoint
      if (is_ept_endpoint(path))
        return PathType::EPTFILE;

      std::string ext = file_path.extension().string();
      if (ext == ".vpc" || ext == ".vpc") return PathType::VPCFILE;
      if (ext == ".las" || ext == ".LAS") return PathType::LASFILE;
      if (ext == ".laz" || ext == ".LAZ") return PathType::LASFILE;
      if (ext == ".lax" || ext == ".LAX") return PathType::LAXFILE;
      if (ext == ".pcd" || ext == ".PCD") return PathType::PCDFILE;
      return PathType::OTHERFILE;
    }
    else if (std::filesystem::is_directory(path))
    {
      return PathType::DIRECTORY;
    }
    else
    {
      return PathType::UNKNOWNFILE;
    }
  }
  else
  {
    return PathType::MISSINGFILE;
  }
}


uint64_t FileCollection::get_total_points() const
{
  uint64_t total = 0;
  for (const Header& h : headers) total += h.number_of_point_records;
  return total;
}

FileCollection::FileCollection()
{
  clear();
}

FileCollection::~FileCollection()
{
  // QueryRecord owns its shape
}

void FileCollectionIndex::add(double xmin, double ymin, double xmax, double ymax)
{
  bboxes.emplace_back(xmin, ymin, xmax, ymax);
}

void FileCollectionIndex::set(int i, double xmin, double ymin, double xmax, double ymax)
{
  bboxes[i] = Rectangle(xmin, ymin, xmax, ymax);
}

bool FileCollectionIndex::has_overlap(double xmin, double ymin, double xmax, double ymax) const
{
  for (const auto& bbox : bboxes)
  {
    if (!(xmax < bbox.xmin() || xmin > bbox.xmax() || ymax < bbox.ymin() || ymin > bbox.ymax()))
    {
      return true;
    }
  }
  return false;
}

std::vector<int> FileCollectionIndex::get_overlaps(double xmin, double ymin, double xmax, double ymax) const
{
  std::vector<int> overlaps;
  for (size_t i = 0; i < bboxes.size(); ++i)
  {
    const auto& bbox = bboxes[i];

    if (xmin <= bbox.xmax() && xmax >= bbox.xmin() && ymin <= bbox.ymax() && ymax >= bbox.ymin())
    {
      overlaps.push_back(i);
    }
  }

  return overlaps;
}
