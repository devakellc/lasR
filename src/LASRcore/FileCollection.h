#ifndef LASCATALOG_H
#define LASCATALOG_H

#include "error.h"
#include "CRS.h"

#include "Chunk.h"
#include "Shape.h"
#include "Header.h"
#include "EPTio.h"

#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <filesystem>
#include <memory>

enum PathType {DIRECTORY, VPCFILE, LASFILE, LAXFILE, PCDFILE, OTHERFILE, MISSINGFILE, UNKNOWNFILE, DATAFRAME, XPTR, REMOTELASFILE, EPTFILE, REMOTEEPTFILE, MIXEDFILE};

bool is_ept_endpoint(const std::string& path);

class Header;
class EptGdalTuning;

// A file read() left out of the collection, with a warning. `unreadable` tells a file that could not
// be read from one that was read and holds no point
struct DiscardedFile
{
  std::string path;
  std::string reason;
  bool unreadable;
};

class FileCollectionIndex
{
private:
  std::vector<Rectangle> bboxes;

public:
  void add(double xmin, double ymin, double xmax, double ymax);
  void set(int i, double xmin, double ymin, double xmax, double ymax);
  const Rectangle& get(int i) const { return bboxes[i]; };
  bool has_overlap(double xmin, double ymin, double xmax, double ymax) const;
  std::vector<int> get_overlaps(double xmin, double ymin, double xmax, double ymax) const;
};


class FileCollection
{
public:
  FileCollection();
  ~FileCollection();
  bool read(const std::vector<std::string>& files, bool progress = false, bool inspection = false);
  bool write_vpc(const std::string& file, const CRS& crs, bool absolute_path, bool use_gpstime);
  bool is_source_vpc() { return use_vpc; };
  void set_inspection(bool inspection) { this->inspection = inspection; };
  void set_buffer(double buffer) { this->buffer = buffer; };
  void set_independent_files(bool value) { independent_files = value; };
  bool get_independent_files() const { return independent_files; };
  void add_query(double xmin, double ymin, double xmax, double ymax);
  void add_query(double xcenter, double ycenter, double radius);
  bool set_aoi(const std::string& wkt);
  const PolygonShape* get_aoi() const { return aoi.get(); };
  bool set_noprocess(const std::vector<bool>& b);
  bool set_chunk_size(double size);
  bool set_chunk_size(double size, bool strict_clip);
  bool partition_ept(int target_partitions);
  // What keeps partition_ept() from cutting an endpoint into cells, whatever the pipeline: a chunk
  // size, which cuts it the way the user asked, or independent files, where an endpoint is one job
  static bool keeps_ept_chunks(double chunk_size, bool independent_files) { return chunk_size > 0 || independent_files; };
  bool set_auto_chunk(double budget_bytes, double bytes_per_point, double bytes_per_area);
  size_t estimate_points(double xmin, double ymin, double xmax, double ymax);
  size_t get_point_size() const;
  bool get_chunk(int index, Chunk& chunk) const;
  int get_number_chunks() const;
  int get_number_files() const;
  int get_number_indexed_files() const;
  PathType get_format() const;
  double get_buffer() const { return buffer; };
  double get_xmin() const { return xmin; };
  double get_ymin() const { return ymin; };
  double get_zmin() const { return zmin; };
  double get_xmax() const { return xmax; };
  double get_ymax() const { return ymax; };
  double get_zmax() const { return zmax; };
  // Total number of points across every header in the collection. Used by
  // the COPC writer to size the octree's auto max_depth correctly when
  // merging multiple files into a single output (the per-tile header count
  // alone is too small).
  uint64_t get_total_points() const;
  void set_crs(const CRS& crs) { this->crs = crs; };
  CRS get_crs() const { return crs; };
  std::vector<CRS> get_crs_list() const; // the distinct CRS of the files, in the order of the files
  const std::vector<std::filesystem::path>& get_files() const;
  const std::vector<Header>& get_headers() const { return headers; };
  // The files read() left out of the collection (unreadable, empty) with a warning, each with the
  // reason. The plan of a pipeline names them all and a checkpointed run refuses the unreadable ones
  const std::vector<DiscardedFile>& get_discarded_files() const { return discarded_files; };
  bool has_complete_bounds() const;
  // The name of the chunk of a file read whole, which replaces the '*' of an output path
  static std::string chunk_name(const std::string& file);
  bool check_spatial_index();
  void set_all_indexed();
  void clear();
  bool file_exists(std::string& file);
  // The metadata index of each EPT endpoint, keyed by its path. get_ept_index() is the one of a
  // collection made of a single endpoint, null otherwise
  const std::unordered_map<std::string, std::shared_ptr<EPTio::HierarchyIndex>>& get_ept_indexes() const { return ept_indexes; }
  std::shared_ptr<const EPTio::HierarchyIndex> get_ept_index() const
  {
    if (files.size() != 1) return nullptr;
    auto it = ept_indexes.find(files[0].string());
    return it == ept_indexes.end() ? nullptr : it->second;
  }
  ShapeType get_query_type(int i) const { return queries[i].shape->type(); }

  // Pick the octree depth at which the union of AOI bboxes (each
  // {xmin, ymin, xmax, ymax}) covers at least `target_partitions`
  // integer cells, capped at min(16, max_tile_depth). Used by
  // partition_ept's with-queries path and exposed for unit tests so
  // the same predicate can be exercised without an EPT endpoint.
  // Returns the chosen depth; 0 ≤ d ≤ min(16, max_tile_depth).
  static int ept_pick_depth_for_aois(
      double cube_xmin, double cube_ymin, double cube_size,
      int max_tile_depth, int target_partitions,
      const std::vector<std::array<double, 4>>& aoi_bboxes);

  #ifdef USING_R
  void add_dataframe(double xmin, double ymin, double xmax, double ymax, int npoints);   // Special to build a FileCollection from a data.frame in R
  void add_xptr(Header header);
  #endif

private:
  bool read_vpc(const std::string& file);
  bool add_las_file(std::string file, bool noprocess = false);
  bool add_pcd_file(std::string file, bool noprocess = false);
  bool add_ept_endpoint(std::string path, bool noprocess = false);
  bool add_header(const Header& header, bool noprocess = false);
  bool get_chunk_regular(int index, Chunk& chunk) const;
  bool harmonize_extents();
  bool get_chunk_with_query(int index, Chunk& chunk) const;
  PathType parse_path(const std::string& path);
  void add_query(double xmin, double ymin, double xmax, double ymax, bool strict_clip);
  void add_query(double xmin, double ymin, double xmax, double ymax, bool strict_clip,
                 double owner_xmax, double owner_ymax);  // NaN values fall through to catalog bounds
  void add_query(double xcenter, double ycenter, double radius, bool strict_clip);

private:

  // Bounding box of the file collection
  double xmin;
  double ymin;
  double zmin;
  double xmax;
  double ymax;
  double zmax;

  // CRS retained of the overall collection
  CRS crs;

  // reader mode to support R data.frame
  bool use_dataframe;
  bool use_vpc;
  bool inspection = false;

  // overall parameter to process
  double buffer;
  double chunk_size;
  bool independent_files;

  // information about each file
  std::vector<Header> headers;
  std::vector<std::filesystem::path> files; // path to files
  std::vector<bool> noprocess;              // the file is not processed and is used only for buffering
  std::vector<DiscardedFile> discarded_files; // files left out by read(), with the reason

  // queries, partial read
  FileCollectionIndex file_index;
  // QueryRecord groups the per-query state that the four previous
  // parallel vectors held independently. Using a struct preserves the
  // size invariant by construction (no way to push the shape without
  // the flags) and makes the rebuild in partition_ept a simple
  // vector swap. The shape is owned via unique_ptr.
  //
  // owner_xmax / owner_ymax are NaN by default → get_chunk_with_query
  // falls back to the catalog's xmax/ymax. AOI sub-queries emitted by
  // partition_ept set these to the clamped AOI bbox so the strict-clip
  // rightmost-edge carve-out fires on the AOI boundary.
  //
  // part_of / part_of_area: see Chunk.h. Set by partition_ept on the
  // sub-queries it cuts from a query, or from the whole endpoint.
  struct QueryRecord {
    std::unique_ptr<Shape> shape;
    bool strict_clip = false;
    double owner_xmax = std::nan("");
    double owner_ymax = std::nan("");
    int part_of = -1;
    double part_of_area = 0;
  };
  std::vector<QueryRecord> queries;

  // EPT shared metadata index of each endpoint (built when add_ept_endpoint succeeds)
  std::unordered_map<std::string, std::shared_ptr<EPTio::HierarchyIndex>> ept_indexes;

  // GDAL/VSI tuning applied by add_ept_endpoint for each remote endpoint and
  // undone when the collection is destroyed, i.e. at the end of the exec.
  std::vector<std::unique_ptr<EptGdalTuning>> ept_gdal_tunings;

  void tile_extent(double xmin, double ymin, double xmax, double ymax, double size, std::vector<Shape*>& tiles) const;
  bool tile_cells(double xmin, double ymin, double xmax, double ymax, double size, double& cells) const;
  size_t count_points(double xmin, double ymin, double xmax, double ymax) const;
  double peak_density(const Shape* query, double side) const;

  // Nodes of the last EPT estimate, so a tile is counted in memory instead of traversed again
  struct DensityNode { double xmin, ymin, xmax, ymax; size_t npoints; };
  std::vector<DensityNode> density_nodes;

  // Kept open by add_ept_endpoint, one per endpoint, so estimate_points can query them without re-parsing ept.json
  std::unordered_map<std::string, std::unique_ptr<EPTio>> ept_readers;

  // area of interest clipping every chunk. Shared because each thread copies the Engine and thus
  // the chunks it works on
  std::shared_ptr<const PolygonShape> aoi;
};

#endif
