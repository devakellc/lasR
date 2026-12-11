#ifndef LASCATALOG_H
#define LASCATALOG_H

#include "error.h"
#include "CRS.h"

#include "Chunk.h"
#include "Shape.h"
#include "Header.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <filesystem>

enum PathType {DIRECTORY, VPCFILE, LASFILE, LAXFILE, PCDFILE, OTHERFILE, MISSINGFILE, UNKNOWNFILE, DATAFRAME, XPTR, REMOTELASFILE, EPTFILE, REMOTEEPTFILE, MIXEDFILE};

bool is_ept_endpoint(const std::string& path);

class Header;
class EPTio;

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
  double get_xmax() const { return xmax; };
  double get_ymax() const { return ymax; };
  void set_crs(const CRS& crs) { this->crs = crs; };
  CRS get_crs() const { return crs; };
  std::vector<CRS> get_crs_list() const; // the distinct CRS of the files, in the order of the files
  const std::vector<std::filesystem::path>& get_files() const;
  const std::vector<Header>& get_headers() const { return headers; };
  // The files read() left out of the collection (unreadable, empty) with a warning, each with the
  // reason. The plan of a pipeline names them and a checkpointed run refuses them
  const std::vector<std::pair<std::string, std::string>>& get_discarded_files() const { return discarded_files; };
  bool has_complete_bounds() const;
  // The name of the chunk of a file read whole, which replaces the '*' of an output path
  static std::string chunk_name(const std::string& file);
  bool check_spatial_index();
  void set_all_indexed();
  void clear();
  bool file_exists(std::string& file);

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

private:

  // Bounding box of the file collection
  double xmin;
  double ymin;
  double xmax;
  double ymax;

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
  std::vector<std::pair<std::string, std::string>> discarded_files; // files left out by read(), with the reason

  // queries, partial read
  FileCollectionIndex file_index;
  std::vector<Shape*> queries;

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
