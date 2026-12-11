#ifndef LASRENGINE_H
#define LASRENGINE_H

// R
#ifdef USING_R
#define R_NO_REMAP 1
#include <R.h>
#include <Rinternals.h>
#endif

// LASR
#include "Stage.h"
#include "Profiler.h"

// STL
#include <chrono>
#include <memory>
#include <list>
#include <string>
#include <utility>
#include <vector>

// JSON parser
#include "nlohmann/json.hpp"

class LAS;
class LASpoint;
class LASheader;
class Progress;

class Engine
{
public:
  Engine();
  Engine(const Engine& other);
  ~Engine() noexcept;
  bool parse(const nlohmann::json&, bool progress = false, bool inspection = false); // implemented in parser.cpp
  static std::vector<std::string> stage_names(); // every 'algoname' parse() accepts, implemented in parser.cpp
  // What parse() refuses of independent files that would write the same '*' output, empty when no
  // two of them do. `jobs` holds the name and the file of each job. Implemented in parser.cpp
  static std::string same_output_refusal(const nlohmann::json& stages, const std::vector<std::pair<std::string, std::string>>& jobs);
  nlohmann::json inspection_stages() const;
  bool pre_run();
  bool run();
  bool finish();
  void merge(const Engine& other);
  void clear(bool last = false);
  bool is_parallelizable() const;
  bool is_parallelized() const;
  bool is_streamable() const;
  bool use_rcapi() const;
  bool is_chunk_agnostic();
  bool leaves_points_unchanged() const; // no stage, the reader of an in-memory point cloud aside, changes the points
  double need_buffer();
  double stages_buffer() const; // the buffer the stages ask for, read unless the files are independent
  double memory_per_point() const;
  double memory_per_area() const;
  bool need_points() const;
  bool set_chunk(Chunk& chunk);
  void set_ncpu(int ncpu);
  void set_ncpu_concurrent_files(int ncpu);
  void set_verbose(bool verbose);
  void sort();
  void show_profiling(const std::string& path);
  void set_progress(Progress* progress);
  FileCollection* get_catalog() const { return catalog.get(); };
  // Checkpoint execution uses a fresh clone per chunk. File results are restored
  // in catalog order, including results from chunks completed in earlier runs.
  void checkpoint_redirect(const std::map<std::string, std::string>& outputs);
  bool checkpoint_close();
  std::map<std::string, std::vector<std::string>> checkpoint_outputs() const;
  void checkpoint_restore(const std::map<std::string, std::vector<std::string>>& outputs);

#ifdef USING_R
  SEXP to_R();
#endif
  nlohmann::json to_json();

  Profiler profiler;

private:
  bool run_streamed();
  bool run_loaded();
  void clean();
  double chained_buffer() const;

private:
  int ncpu;
  bool parsed;
  bool inspection;
  bool verbose;
  bool streamable;
  bool parallelizable;
  bool read_payload;
  double buffer;
  double chunk_size;
  bool independent_files;                    // each file is a job read alone: no neighbour, no buffer
  std::vector<int> order;

  PointCloud* las;                           // owned by this
  Point* point;                              // owned by las or by reader_las in streaming mode
  Header* header;                            // owned by las or by reader_las in streaming mode
  std::shared_ptr<FileCollection> catalog;   // owned by this and shared in cloned pipelines
  bool point_cloud_ownership_transfered;

  std::list<std::unique_ptr<Stage>> pipeline;
};

#endif
