#ifndef LASRALGORITHM_H
#define LASRALGORITHM_H

// R
#ifdef USING_R
#define R_NO_REMAP 1
#include <R.h>
#include <Rinternals.h>
#endif

// STL
#include <string>
#include <map>
#include <list>
#include <algorithm>
#include <cmath>
#include <limits>

// lasR
#include "PointCloud.h"
#include "FileCollection.h"
#include "Raster.h"
#include "Vector.h"
#include "Progress.h"
#include "CRS.h"
#include "error.h"
#include "print.h"
#include "PointFilter.h"

// JSON parser
#include "nlohmann/json.hpp"

/* The order the functions are called
 *
 * In Pipeline::parser() to build the pipeline
 *  1. Constructor
 *  2. set_uid()
 *  3. set_ncpu()
 *  4. set_verbose()
 *  5. set_extent()
 *  6. connect()
 *  7. set_parameters()
 *  8. set_crs()
 *  9. get_crs()
 *  10. set_filter()
 *  11. set_output_file()
 * In the copy constructor of a Pipeline
 *  12. clone()
 * In Pipeline::set_chunk()
 *  13. set_chunk()
 *  14. break_pipeline()
 *  15. set_input_file_name()
 * In Pipeline::run()
 *  16. break_pipeline()
 *  17. process()
 *  18. process(LASheader)
 *  19. set_header()
 *  20. process(LAS)
 *  21. write()
 *  22. reset_filter()
 *  23. clear()
 *  24. clean()
 * Pipeline::clear(true)
 *  23. clear(true)
 * Pipeline::merge()
 *  26. merge()
 * Pipeline::sort()
 *  27. sort()
 * Pipeline::to_R()
 *  28. to_R();
 */

class Stage
{
public:
  Stage();
  Stage(const Stage& other); // copy constructor is for multi-threading
  virtual ~Stage() = 0;
  virtual bool process() { return true; };
  virtual bool process(Header*& header) { return true; };
  virtual bool process(Point*& p) { return true; };
  virtual bool process(PointCloud*& las) { return true; };
  virtual bool process(FileCollection*& las) { return true; };
  // Notify output stages when an empty cloud stops the remaining pipeline.
  virtual bool process_empty() { return true; };
  virtual bool break_pipeline() { return false; };
  virtual bool write() { return true; };
  virtual void clear(bool last = false) { return; };
  virtual void set_crs(const CRS& crs) { this->crs = crs; };
  virtual bool set_output_file(const std::string& file) { ofile = file; return true; };
  virtual bool set_input_file_name(const std::string& file) { return true; };
  virtual bool set_header(Header*& header) { return true; };
  virtual bool set_chunk(Chunk& chunk);
  virtual bool set_parameters(const nlohmann::json&) { return true; };
  virtual bool is_streamable() const { return false; };
  virtual bool is_parallelizable() const { return true; }; // concurrent-files
  virtual bool is_parallelized() const { return false; };  // concurrent-points
  virtual bool use_rcapi() const { return false; };
  virtual double need_buffer() const { return 0; };

  // True when the chunks are none of this stage's business: cutting the region of a chunk into
  // smaller chunks, each read with the buffer need_buffer() asks for, changes nothing in what the
  // stage returns or writes. The engine cuts a chunk on its own (FileCollection::partition_ept)
  // only if every stage of the pipeline says so (Engine::is_chunk_agnostic). False by default: a
  // stage is not handed chunks nobody asked for before it is known to cope with them. It stays
  // false for a stage that
  // - reports one result per chunk: a row, a feature, a file, an element of a list;
  // - decides on the chunk itself, its rank or its extent;
  // - derives a point or a pixel from more than the buffer it asks for: a triangulation, a cloth,
  //   a statistic of the whole chunk, an identifier numbered chunk after chunk;
  // - bins the points in a grid that depends on the extent of the chunk: one whose lines are not
  //   exact multiples of its resolution (Grid::has_exact_lattice), or one built on the points of
  //   the chunk, which puts those of its lowest line in the cell above (Grid::cell_from_xy).
  // This is about the stage alone, with an exact input. In a pipeline the input of a stage is what
  // the stages before it left, exact only so far from the edge of a chunk: the engine adds the
  // buffers up along the chain, see Engine::chained_buffer().
  virtual bool is_chunk_agnostic() const { return false; };

  // True when the stage leaves the points as it found them: none deleted, added, edited, moved or
  // reordered. Then the stages after it read what they would read without it, and its buffer
  // serves its own output only. False by default: what a stage does to a point with the buffer it
  // asks for is exact that much less far from the edge of a chunk, and the stages after it read
  // these points. Only looked at for a chunk agnostic stage, see Engine::chained_buffer().
  virtual bool leaves_points_unchanged() const { return false; };

  // Bytes held for a chunk, per point read and per m2 covered. Summed over the pipeline to size it
  virtual double memory_per_point() const { return 0; };
  virtual double memory_per_area() const { return 0; };
  virtual bool need_points() const { return true; };
  virtual void get_extent(double& xmin, double& ymin, double& xmax, double& ymax) { return; };
  virtual double translate_buffer_to_input(double downstream_buffer) const { return downstream_buffer; };

  virtual bool connect(const std::list<std::unique_ptr<Stage>>&, const std::string& uid) { return true; };

  //virtual void convert_units() { return; };

  virtual std::string get_name() const = 0;

  void set_extent(double xmin, double ymin, double xmax, double ymax) { this->xmin = xmin; this->ymin = ymin; this->xmax = xmax; this->ymax = ymax; };
  void set_ncpu(int ncpu) { this->ncpu = ncpu; }
  void set_file_collection(const FileCollection* ctg) { file_collection = ctg; };
  void set_ncpu_concurrent_files(int ncpu) { this->ncpu_concurrent_files = ncpu; }
  void set_verbose(bool verbose) { this->verbose = verbose; };
  void set_uid(std::string s) { uid = s; };
  void set_filter(const std::vector<std::string>& f);
  //void set_filter(const std::string& f);
  void set_progress(Progress* progress) { this->progress = progress; };
  void set_chunk(double xmin, double ymin, double xmax, double ymax) { this->xmin = xmin; this->ymin = ymin; this->xmax = xmax; this->ymax = ymax; };
  void reset_filter() { pointfilter.reset(); };

  std::string get_uid() const { return uid; };
  const std::map<std::string, Stage*>& get_connection() { return connections; };
  CRS get_crs() const { return crs; };

  bool is_valid_pointer(void*) const;

  // The default method consists in returning the string 'ofile'.
  #ifdef USING_R
  virtual SEXP to_R();
  #endif

  virtual nlohmann::json to_json() const;

  // For multi-threading when processing several files in parallel.
  // Each stage MUST have a clone() method to create a copy of itself sharing or not the resources.
  // Each stage CAN have a merge() method to merge the output computed in each thread.
  // Each stage must update the pointers to the other stages it depends on. This performed
  // in the copy constructor of the pipeline.
  // Each stage can have a sort member call by the pipeline to reorder and preserve order when computing in parallel
  virtual Stage* clone() const = 0;
  virtual void merge(const Stage* other) { return; };
  virtual void sort(const std::vector<int>& order) { return; };
  void update_connection(Stage* stage);


protected:
  // The files to process, set on the main thread when the pipeline is parsed. Null without a collection
  const FileCollection* file_collection = nullptr;

  void set_connection(Stage* stage);
  Stage* search_connection(const std::list<std::unique_ptr<Stage>>&, const std::string& uid);

  double convert_units(double) const;

  // Where a point falls relative to the area of interest. Without one every point is inside and
  // nothing is ever discarded
  enum AOIposition { AOI_INSIDE, AOI_BUFFER, AOI_OUTSIDE };
  bool aoi_contains(double x, double y) const { return aoi == nullptr || aoi->contains(x, y); };
  AOIposition aoi_position(double x, double y) const
  {
    if (aoi_contains(x, y)) return AOI_INSIDE;
    return aoi->near_boundary(x, y, buffer) ? AOI_BUFFER : AOI_OUTSIDE;
  };

  // Whether a point is in the buffer of the chunk, or outside the area of interest. Every reader
  // flags these points when it hands them over, with the test below, against the chunk and the
  // area of interest in the coordinates they were made in. A stage that moves the points
  // (transform_crs) sets buffer_from_flag: the reprojected bounds are not the reprojected region
  // (a circle or a polygon in metres is neither in degrees, and coordinates rounded to the new
  // scale can land a hair outside the box), so only the flag still tells.
  bool is_buffer_point(Point* p) const
  {
    if (buffer_from_flag) return p->get_buffered();
    return p->get_buffered() || in_buffer(p) || !aoi_contains(p->get_x(), p->get_y());
  }

  // A chunk owns the region it was asked for, grown by the buffer its stages need and within EPSILON
  // of that: the readers query the same region grown the same way, so a point the query returns is
  // never dropped here. A tile or a file shared by several parts of an area of interest also holds
  // the other parts' points: they belong to their own chunk, and keeping them here inflates every
  // stage sized on the cloud extent (the CSF cloth, the rasters), which is what made a zone of many
  // scattered plots run out of memory
  bool in_chunk(double x, double y) const
  {
    // A chunk that is a whole file has nothing to clip: its reader already returns exactly that file
    if (!clip_to_chunk) return true;

    if (x < qxmin - buffer - EPSILON || x > qxmax + buffer + EPSILON) return false;
    if (y < qymin - buffer - EPSILON || y > qymax + buffer + EPSILON) return false;

    if (circular)
    {
      // The rectangle above is the circle's own box, so the centre and the radius follow from it
      double cx = (qxmin + qxmax) / 2;
      double cy = (qymin + qymax) / 2;
      double radius = (qxmax - qxmin) / 2 + buffer + EPSILON;
      double dx = cx - x;
      double dy = cy - y;
      return dx * dx + dy * dy <= radius * radius;
    }

    return true;
  };

  // A point of the chunk outside the region the chunk was asked for is a buffer point. As in
  // in_chunk() that region is the query's own rectangle and not xmin..ymax, which are clamped to the
  // extent of the files: a circle rebuilt from a clamped box is a smaller one centred elsewhere, and
  // the points of the requested circle it leaves out would be taken for buffer points
  bool in_buffer(Point* p) const
  {
    if (!clip_to_chunk) return p->inside_buffer(xmin, ymin, xmax, ymax, circular);
    if (qrounding == 0 && qcarried == 0) return p->inside_buffer(qxmin, qymin, qxmax, qymax, circular);

    // The region was moved with the points (Chunk::move_query()), and the moved coordinates were
    // stored rounded to their storage unit: a point of the region may be stored a little outside it.
    // The region is grown by as much, in the units the coordinates are stored in now. A buffer point
    // stored within that margin is taken for a point of the region, never one of the region for a
    // buffer point
    double x = p->get_x();
    double y = p->get_y();
    double ux = storage_unit(p, AttributeCore::X, x);
    double uy = storage_unit(p, AttributeCore::Y, y);
    double carried = qcarried * std::max(ux, uy);
    double mx = qrounding * ux + carried + EPSILON;
    double my = qrounding * uy + carried + EPSILON;
    if (x < qxmin - mx || x > qxmax + mx) return true;
    if (y < qymin - my || y > qymax + my) return true;

    if (circular)
    {
      double cx = (qxmin + qxmax) / 2;
      double cy = (qymin + qymax) / 2;
      double radius = (qxmax - qxmin) / 2 + std::hypot(qrounding * ux, qrounding * uy) + carried + EPSILON;
      double dx = cx - x;
      double dy = cy - y;
      return dx * dx + dy * dy > radius * radius;
    }

    return false;
  };

  // The distance between two values a coordinate can be stored as, around 'value': the scale factor
  // of an integer coordinate, the spacing of the floats there for a float. A double stores the value
  // it is given
  static double storage_unit(const Point* p, AttributeCore axis, double value)
  {
    const Attribute& attribute = p->schema->attributes[axis];
    if (attribute.type == AttributeType::INT32) return attribute.scale_factor;
    if (attribute.type != AttributeType::FLOAT) return 0;
    float v = std::fabs(static_cast<float>(value));
    return (double)std::nextafter(v, std::numeric_limits<float>::infinity()) - v;
  };

protected:
  int ncpu;
  int ncpu_concurrent_files;
  double xmin;
  double ymin;
  double xmax;
  double ymax;
  double buffer;
  bool circular;
  bool clip_to_chunk;
  bool buffer_from_flag; // see Chunk::buffer_from_flag and is_buffer_point()
  // The region the chunk was asked for: xmin..ymax are clamped to the extent of the files
  double qxmin;
  double qymin;
  double qxmax;
  double qymax;
  // How far the stages that moved the region may have stored its points outside it, see Chunk
  double qrounding;
  double qcarried;
  std::shared_ptr<const PolygonShape> aoi;
  bool verbose;
  CRS crs;
  std::string ifile;
  std::string ofile;
  std::string uid;
  std::vector<std::string> filters;
  PointFilter pointfilter;
  Progress* progress;
  std::map<std::string, Stage*> connections;

#ifdef USING_R
  int nsexpprotected;
#endif
};

class StageWriter : public Stage
{
public:
  StageWriter();
  StageWriter(const StageWriter& other);
  void merge(const Stage* other) override;
  void sort(const std::vector<int>& order) override;
  const std::vector<std::string>& get_written() const { return written; }
  void set_written(const std::vector<std::string>& files) { written = files; }

  // Finishes the file of the current chunk and tells if all of it reached the disk. Only for a
  // stage that writes one file per chunk: a file shared by all the chunks stays open
  virtual bool close_output() { return true; }

  #ifdef USING_R
  SEXP to_R() override;
  #endif

  nlohmann::json to_json() const override;

  // One output file per chunk, named from the chunk: the output path is a template with '*'.
  // Such a stage is never chunk agnostic, see Stage::is_chunk_agnostic()
  bool writes_per_chunk_files() const { return !merged && template_filename.find('*') != std::string::npos; };

protected:
  bool merged;
  std::string template_filename;
  std::vector<std::string> written;
};

class StageRaster : public StageWriter
{
public:
  StageRaster();
  StageRaster(const StageRaster& other);
  ~StageRaster() override;
  bool set_chunk(Chunk& chunk) override;
  void set_crs(const CRS& crs) override;
  bool set_input_file_name(const std::string& file) override;
  bool set_output_file(const std::string& file) override;
  bool write() override;
  bool close_output() override { return merged ? true : raster.close(); }
  //void clear(bool last) override;
  const Raster& get_raster() { return raster; };

  double memory_per_area() const override { return raster.get_xres() > 0 ? 4.0*raster.get_nbands()/(raster.get_xres()*raster.get_yres()) : 0; };

protected:
  Raster raster;
};

class StageVector : public StageWriter
{
public:
  StageVector();
  StageVector(const StageVector& other);
  ~StageVector() override;
  bool set_chunk(Chunk& chunk) override;
  void set_crs(const CRS& crs) override;
  bool set_input_file_name(const std::string& file) override;
  bool set_output_file(const std::string& file) override;
  bool close_output() override { return merged ? true : vector.close(); }
  //void clear(bool last) override;
  Vector& get_vector() { return vector; };

protected:
  Vector vector;
};

// Interface for stages that produce tree tops. Segmentation stages take their seeds
// through it, so any detector implementing it is accepted.
class StageMaxima
{
public:
  virtual ~StageMaxima() = default;
  virtual std::vector<PointLAS>& get_maxima() = 0;
};

class StageMatrix : public Stage
{
public:
  StageMatrix();
  StageMatrix(const StageMatrix& other);
  void merge(const Stage* other) override;
  void transform(double& x, double& y, double& z);

  #ifdef USING_R
    SEXP to_R() override;
  #endif

  nlohmann::json to_json() const override;

protected:
  double matrix[4][4];
};

template <typename T>
std::vector<T> get_vector(const nlohmann::json& element)
{
  std::vector<T> result;

  if (element.is_array())
  {
    for (const auto& item : element)
    {
      result.push_back(item.get<T>());
    }
  }
  else if (element.is_null()) // Handle the case where the element is null
  {
    // No action needed; result is already an empty vector
  }
  else
  {
    result.push_back(element.get<T>());
  }

  return result;
}

#ifdef USING_R
SEXP string_address_to_sexp(const std::string& addr);
#endif

#endif
