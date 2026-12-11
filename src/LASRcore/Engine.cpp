#include "Engine.h"
#include "PointCloud.h"
#include "FileCollection.h"
#include "Stage.h"
#include "Progress.h"
#include "macros.h"
#include "openmp.h"

#include <algorithm>
#include <map>
#include <unordered_map>
#include <stdexcept>

Engine::Engine()
{
  ncpu = 1;
  parsed = false;
  inspection = false;
  verbose = false;
  streamable = true;
  read_payload = false;
  buffer = 0;
  chunk_size = 0;
  independent_files = false;

  header = nullptr;
  point = nullptr;
  las = nullptr;
  catalog = nullptr;

  point_cloud_ownership_transfered = false;
}

// The copy constructor is used for multi-threading. It creates a copy of the pipeline
// where each stage is deep copied but with shared resources  such as file connection and
// gdal datasets
Engine::Engine(const Engine& other)
{
  ncpu = other.ncpu;
  parsed = other.parsed;
  inspection = other.inspection;
  verbose = other.verbose;
  streamable = other.streamable;
  read_payload = other.read_payload;
  buffer = other.buffer;
  chunk_size = other.chunk_size;
  independent_files = other.independent_files;
  profiler = other.profiler;

  header = nullptr;
  point = nullptr;
  las = nullptr;

  catalog = other.catalog;

  point_cloud_ownership_transfered = other.point_cloud_ownership_transfered;

  for (const auto& stage : other.pipeline)
  {
    Stage* ptr = stage->clone();
    pipeline.push_back(std::unique_ptr<Stage>(ptr));
  }

  // At this stage, we have a clone of the pipeline. However some stages may contain a pointer
  // to another stage they are connected to. The pointers have been copied 'has is' because
  // we don't the new address of the stages. We need to update the connections to other stages
  // with the new addresses.
  // We can loop over all the stages, and for each stage that come after this one, update the
  // connections with this stage. The matching is done by the UID of each stage so if the two
  // stage are not connected nothing happens.
  for (auto it1 = pipeline.begin(); it1 != pipeline.end(); ++it1)
  {
    for (auto it2 = it1; it2 != pipeline.end(); ++it2)
    {
      (*it2)->update_connection(it1->get());
    }
  }
}

// Never throws: it runs during the unwinding of an exception too. The outputs the run did not
// finish (finish()) are closed by clear(true) as they are.
Engine::~Engine() noexcept
{
  clear(true);
  clean();
}

void Engine::checkpoint_redirect(const std::map<std::string, std::string>& outputs)
{
  // Like pre_run() and run(): the pipeline of a read-only plan is never given outputs to write
  if (inspection) throw std::runtime_error("An inspected pipeline cannot be executed");

  for (auto& stage : pipeline)
  {
    auto it = outputs.find(stage->get_uid());
    if (it != outputs.end() && !stage->set_output_file(it->second))
      throw std::runtime_error(last_error);
  }
}

// A LAS or PCD writer finishes its file in write(). GDAL finishes a raster or a vector file when
// it is closed, long after write() returned: close them here and fail the chunk like a writer does
bool Engine::checkpoint_close()
{
  for (auto& stage : pipeline)
  {
    auto* writer = dynamic_cast<StageWriter*>(stage.get());
    if (writer && !writer->close_output())
    {
      last_error = "in '" + stage->get_name() + "' while writing the output: " + last_error;
      return false;
    }
  }
  return true;
}

std::map<std::string, std::vector<std::string>> Engine::checkpoint_outputs() const
{
  std::map<std::string, std::vector<std::string>> outputs;
  for (auto& stage : pipeline)
  {
    const auto* writer = dynamic_cast<const StageWriter*>(stage.get());
    if (writer) outputs[stage->get_uid()] = writer->get_written();
  }
  return outputs;
}

void Engine::checkpoint_restore(const std::map<std::string, std::vector<std::string>>& outputs)
{
  for (auto& stage : pipeline)
  {
    auto* writer = dynamic_cast<StageWriter*>(stage.get());
    auto it = outputs.find(stage->get_uid());
    if (writer && it != outputs.end()) writer->set_written(it->second);
  }
}

bool Engine::pre_run()
{
  if (inspection)
  {
    last_error = "An inspected pipeline cannot be executed";
    return false;
  }

  FileCollection* ctg = catalog.get();
  for (auto&& stage : pipeline)
  {
    bool success = stage->process(ctg);
    if (!success)
    {
      last_error = "in '" + stage->get_name() + "' while processing the catalog: " + last_error; // # nocov
      return false; // # nocov
    }
  }

  return true;
}

bool Engine::run()
{
  if (inspection)
  {
    last_error = "An inspected pipeline cannot be executed";
    return false;
  }

  bool success;

  // A reader may throw (LASlib throws its errors, the parallel decoder those of its threads): the
  // stages still release the chunk and the point cloud is freed before the error goes up
  try
  {
    if (streamable)
      success = run_streamed();
    else
      success = run_loaded();
  }
  catch (...)
  {
    try { clear(); } catch (...) {} // the first error is the one to report
    clean();
    throw;
  }

  // Cleanup of the chunk. A file of the chunk was finished by write() when the chunk succeeded.
  // When it failed, the error is the one of the stage that failed: what the cleanup could not
  // close is reported in a warning and does not replace it.
  std::string error = last_error;
  clear();
  clean();
  if (!success) last_error = error;

  return success;
}

// Finishes the outputs the stages keep open from one chunk to the next (one file for all the
// chunks). This is the run's to do, once, after the last chunk and only if every chunk succeeded:
// clear(true) is cleanup, which closes what is left on any other path and never throws. Every
// stage is finished even after one failed: the first failure is the error of the run, the others
// are reported in warnings.
bool Engine::finish()
{
  bool success = true;
  std::string error;

  for (auto&& stage : pipeline)
  {
    bool finished = false;
    try
    {
      finished = stage->finish();
    }
    catch (const std::exception& e)
    {
      last_error = e.what();
    }
    catch (...)
    {
      last_error = "unknown error"; // # nocov
    }

    if (finished) continue;

    std::string message = "in '" + stage->get_name() + "' while finishing the output: " + last_error;
    if (success)
      error = message;
    else
      warning("%s\n", message.c_str());
    success = false;
  }

  if (!success) last_error = error;
  return success;
}

bool Engine::run_streamed()
{
  bool success;
  bool last_point = false;

  // To handle user interruption
  Progress prg(false);
  prg.set_total(INT64_MAX);

  size_t i = -1;
  while(!last_point)
  {
    i++;
    prg++;
    if (prg.interrupted())
    {
      last_error = "Execution interrupted. Output files have been created on disk with partial results and were not cleaned.";
      return false;
    }

    for (auto&& stage : pipeline)
    {
      // Some stage process the header. The first stage being a reader, the LASheader, which is
      // initially nullptr, will be initialized by pipeline[0]
      success = stage->process(header);
      if (!success)
      {
        last_error = "in '" + stage->get_name() + "' while processing the header: " + last_error;
        return false;
      }

      // Special case: pipeline[0] could be write_lax, in this case the first stage does not
      // initialize the header. We must go to pipeline[1] immediately
      if (header == nullptr) continue;

      // There is no point to read
      uint64_t npoints = 0;
      npoints += header->number_of_point_records;
      if (npoints == 0) { last_point = true; break; }

      // Some stages need the header to get initialized (write_las is the only one)
      success = stage->set_header(header);

      if (!success)
      {
        last_error = "in '" + stage->get_name() + "' while processing the header: " + last_error; // # nocov
        return false; // # nocov
      }

      // Each stage process the LASpoint. The first stage being a reader, the LASpoint, which is
      // initially nullptr, will be initialized by pipeline[0]
      if (read_payload)
      {
        success = stage->process(point);

        if (!success)
        {
          last_error = "in '" + stage->get_name() + "' while processing a point: " + last_error; // # nocov
          return false; // # nocov
        }

        if (point == nullptr)
        {
          last_point = true;
          break;
        }
      }
      else
      {
        last_point = true;
      }
    }
  }

  if (i == 0)
  {
    order.pop_back();
  }

  // Each stage is writing its own output
  for (auto&& stage : pipeline)
  {
    success = stage->write();
    if (!success)
    {
      last_error = "in '" + stage->get_name() + "' while writing the output: " + last_error;
      return false;
    }

    stage->reset_filter();
  }

  return true;
}

bool Engine::run_loaded()
{
  bool success;

  for (auto stage_it = pipeline.begin(); stage_it != pipeline.end(); ++stage_it)
  {
    auto& stage = *stage_it;
    if (Progress::interrupted())
    {
      last_error = "Execution interrupted. Output files have been created on disk with partial results and were not cleaned.";
      return false;
    }

    profiler.tic();

    if (verbose) print("Stage: %s\n", stage->get_name().c_str());

    // Some stages are capable of breaking the pipeline if a conditional statement is met
    if (stage->break_pipeline())
    {
      order.pop_back();
      break;
    }

    // Some stages need no input, they are connected to another stage
    // (such as pit_fill which is connected to a raster stage and does not need any point)
    success = stage->process();
    if (!success)
    {
      last_error = "in '" + stage->get_name() + "' while processing: " + last_error;
      return false;
    }

    // Some stages process the header. The first stage being a reader, the LASheader, which is
    // initially nullptr, will be initialized by pipeline[0]
    success = stage->process(header);
    if (!success)
    {
      last_error = "in '" + stage->get_name() + "' while processing the header: " + last_error;
      return false;
    }

    // Special case: pipeline[0] could be write_lax, in this case the first stage does not
    // initialize the header. We must go to pipeline[1] immediately
    if (header == nullptr) continue;

    // There is no point to read
    uint64_t npoints = 0;
    npoints += header->number_of_point_records;
    if (npoints == 0)
    {
      order.pop_back();
      for (auto remaining = stage_it; remaining != pipeline.end(); ++remaining)
      {
        if ((*remaining)->break_pipeline()) break;
        if (!(*remaining)->process_empty())
        {
          last_error = "in '" + (*remaining)->get_name() + "' while processing an empty point cloud: " + last_error;
          return false;
        }
      }
      for (auto&& stage : pipeline) stage->reset_filter();
      return true;
    }

    // Some stages need the header to get initialized (write_las is the only one)
    success = stage->set_header(header);

    if (!success)
    {
      last_error = "in '" + stage->get_name() + "' while processing the header: " + last_error; // # nocov
      return false; // # nocov
    }

    // The pipeline is not streamable we need an object that stores and spatially index all the points
    // Each stage process the LAS. The first stage being a reader, the LAS, which is initially nullptr,
    // will be initialized by pipeline[0] (or pipeline[1] if there is a write_lax stage)
    if (read_payload)
    {
      success = stage->process(las);
      if (!success)
      {
        last_error = "in '" + stage->get_name() + "' while processing the point cloud: " + last_error;
        return false;
      }
    }

    // Each stage is writing its own output
    success = stage->write();
    if (!success)
    {
      last_error = "in '" + stage->get_name() + "' while writing the output: " + last_error;
      return false;
    }

    profiler.toc();
    profiler.insert(stage->get_name());
  }

  for (auto&& stage : pipeline)
  {
    stage->reset_filter();
  }

  return true;
}

void Engine::merge(const Engine& other)
{
  order.insert(order.end(), other.order.begin(), other.order.end());
  profiler.profiles.insert(profiler.profiles.end(), other.profiler.profiles.begin(), other.profiler.profiles.end());

  auto it1 = this->pipeline.begin();
  auto it2 = other.pipeline.begin();

  while (it1 != this->pipeline.end() && it2 != other.pipeline.end())
  {
    (*it1)->merge(it2->get());
    ++it1;
    ++it2;
  }
}

bool Engine::set_chunk(Chunk& chunk)
{
  if (inspection)
  {
    last_error = "An inspected pipeline cannot initialize execution chunks";
    return false;
  }

  order.push_back(chunk.id);

  profiler.tic();

  for (auto&& stage : pipeline)
  {
    if (!stage->set_chunk(chunk))
    {
      last_error = "in " + stage->get_name() + " while initalizing chunk: " + last_error; // # nocov
      return false; // # nocov
    }

    if (stage->break_pipeline())
    {
      break;
    }

    if (!stage->set_input_file_name(chunk.name))
    {
      last_error = "in " + stage->get_name() + " while initalizing file: " + last_error; // # nocov
      return false; // # nocov
    }
  }

  profiler.toc();

  if (buffer > 0) profiler.insert("Buffering");

  return true;
}

void Engine::set_progress(Progress* progress)
{
  for (auto&& stage : pipeline) stage->set_progress(progress);
}

void Engine::set_ncpu(int ncpu)
{
  if (ncpu > available_threads())
  {
    warning("Number of cores requested %d but only %d available", ncpu, available_threads()); // # nocov
    ncpu = available_threads(); // # nocov
  }

  this->ncpu = ncpu;
  for (auto&& stage : pipeline) stage->set_ncpu(ncpu);
}

void Engine::set_ncpu_concurrent_files(int ncpu)
{
  for (auto&& stage : pipeline) stage->set_ncpu_concurrent_files(ncpu);
}


void Engine::set_verbose(bool verbose)
{
  this->verbose = verbose;
  for (auto&& stage : pipeline) stage->set_verbose(verbose);
}

nlohmann::json Engine::inspection_stages() const
{
  nlohmann::json stages = nlohmann::json::array();
  for (const auto& stage : pipeline)
  {
    nlohmann::json entry = {
      {"uid", stage->get_uid()},
      {"name", stage->get_name()},
      {"streamable", stage->is_streamable()},
      {"read_points", stage->need_points()},
      {"parallelizable", stage->is_parallelizable()},
      {"parallelized", stage->is_parallelized()},
      {"use_rcapi", stage->use_rcapi()},
      {"required_buffer", stage->need_buffer()}
    };
    if (dynamic_cast<const StageRaster*>(stage.get())) entry["output_type"] = "raster";
    else if (dynamic_cast<const StageVector*>(stage.get())) entry["output_type"] = "vector";

    // Tree tops, whatever the stage that finds them: what the segmentation stages connect to
    entry["maxima"] = dynamic_cast<const StageMaxima*>(stage.get()) != nullptr;

    // The CRS of the points once the stage ran, as the second pass of parse() resolved it. It
    // follows set_crs and transform_crs without the caller knowing which stages change the CRS
    const CRS crs = stage->get_crs();
    entry["crs_wkt"] = crs.is_valid() ? crs.get_wkt() : "";

    // What only the stage knows about itself
    stage->inspect(entry);

    stages.push_back(std::move(entry));
  }
  return stages;
}

bool Engine::is_streamable() const
{
  bool b = true;
  for (auto&& stage : pipeline)
  {
    if (!stage->is_streamable())
    {
      b = false;
      break;
    }
  }

  return b;
}

bool Engine::is_parallelizable() const
{
  bool b = true;
  for (auto&& stage : pipeline)
  {
    if (!stage->is_parallelizable())
    {
      b = false;
      break;
    }
  }

  return b;
}

bool Engine::is_parallelized() const
{
  bool b = false;
  for (auto&& stage : pipeline)
  {
    if (stage->is_parallelized())
    {
      b = true;
      break;
    }
  }

  return b;
}

bool Engine::use_rcapi() const
{
  bool b = false;
  for (auto&& stage : pipeline)
  {
    if (stage->use_rcapi())
    {
      b = true;
      break;
    }
  }

  return b;
}

bool Engine::is_chunk_agnostic()
{
  for (auto&& stage : pipeline)
  {
    // The plan of a pipeline parses it without a collection when it does not open its inputs, and
    // parse() then puts a LAS reader where execution builds the reader of the inputs. The gate of
    // execute() asks this of one EPT endpoint only, whose reader (LASRmultireader) is agnostic
    if (inspection && catalog == nullptr && stage->get_name() == "reader_las") continue;

    if (!stage->is_chunk_agnostic())
      return false;
  }

  // Each stage is agnostic with an exact input and the buffer it asks for. The run must have the
  // buffer the stages need together. need_buffer() is less than that: it takes the largest buffer
  // where the chain adds them up, and it does not count the streamable stages, whose chunks are
  // the files or the queries of the user, which have no neighbour to complete. A chunk cut in two
  // has one. A pipeline that falls short keeps its chunks, unless the user gives that buffer.
  return chained_buffer() <= need_buffer();
}

// True when no stage of the pipeline changes the points it is given (Stage::leaves_points_unchanged).
// An in-memory point cloud is handed as it is to every chunk of a run (LASRreaderxptr): what a stage
// changes in it for a chunk is what the chunks after it read. The reader of that cloud is left out:
// it only flags the points against the chunk it reads, again for every chunk.
bool Engine::leaves_points_unchanged() const
{
  for (auto&& stage : pipeline)
  {
    if (stage->get_name() == "reader_externalptr") continue;
    if (!stage->leaves_points_unchanged()) return false;
  }

  return true;
}

// The buffer a chunk must be read with for every stage to return, on a chunk cut in several, what
// it returns on the whole: how far from the chunk the points read must be the ones of the whole.
//
// A stage is exact at a place when its input is exact within its own buffer of that place. Past
// that, near the outer edge of what the chunk read, it works on a truncated neighbourhood: a noise
// filter counts fewer neighbours than a point has and flags it. What the stage leaves there is
// wrong, and the stages that read it must not reach that far. So the buffer of a stage adds to
// what the readers of its output need:
// - a stage that changes the points is read by every stage after it;
// - a stage that leaves them unchanged (a raster) is read only by the stages connected to it, and
//   otherwise its buffer serves its own output, where the largest one is enough.
// With a noise filter of 1 m before a raster of 1 m, a chunk writes the pixels up to 1 m beyond its
// edge, from points that need their neighbours 1 m further: 2 m, where the largest buffer is 1 m.
// Two chunks then write different values in the pixels along their common edge and the one written
// last stays, which also makes the result change from one run to the next.
double Engine::chained_buffer() const
{
  double points = 0;                      // how far the stages already seen need the points exact
  std::map<const Stage*, double> asked;   // how far they need the output of a stage connected to them

  for (auto it = pipeline.rbegin(); it != pipeline.rend(); ++it)
  {
    Stage* stage = it->get();

    // How far the output of this stage must be exact, then its input
    double output = 0;
    auto found = asked.find(stage);
    if (found != asked.end()) output = found->second;
    if (!stage->leaves_points_unchanged()) output = MAX(output, points);

    double input = output + stage->need_buffer();

    // Its input is the points, and the output of the stages it is connected to
    for (const auto& connection : stage->get_connection())
    {
      double& a = asked[connection.second];
      a = MAX(a, input);
    }
    points = MAX(points, input);

    // In the units of the points as the stages before this one see them
    points = stage->translate_buffer_to_input(points);
    for (auto& a : asked) a.second = stage->translate_buffer_to_input(a.second);
  }

  return points;
}

bool Engine::need_points() const
{
  bool b = false;
  for (auto&& stage : pipeline)
  {
    if (stage->need_points())
    {
      b = true;
      break;
    }
  }

  return b;
}

double Engine::need_buffer()
{
  // An independent file is read alone, whatever the stages ask for. The mode is the one parse()
  // read on the catalog, also when it was parsed without its files (the plan of remote inputs)
  if (independent_files) return 0;

  return MAX(buffer, stages_buffer());
}

double Engine::stages_buffer() const
{
  double required = 0;

  for (auto it = pipeline.rbegin(); it != pipeline.rend(); ++it)
  {
    Stage* stage = it->get();
    if (!stage->is_streamable())
    {
      required = MAX(required, stage->need_buffer());
    }

    required = stage->translate_buffer_to_input(required);
  }

  return required;
}

double Engine::memory_per_point() const
{
  double memory = 0;
  for (auto&& stage : pipeline) memory += stage->memory_per_point();
  return memory;
}

double Engine::memory_per_area() const
{
  double memory = 0;
  for (auto&& stage : pipeline) memory += stage->memory_per_area();
  return memory;
}

void Engine::sort()
{
  // The vector 'order' contain the chunk IDs in the order they were computed. In sequential processing
  // this order is trivially 1 2 3 4 5 ... but in parallel the order is unpredictable like 1 5 3 2 4.
  // sorting reorder the results such as parallel processing is order preserving. BUT !! Some chunk may
  // be skipped if some file are flagged as 'noprocess' (buffer) only. In this case the order is
  // 1 5 2 4 with the last index being 5 but only for 4 output. This segfault see #22. Consequently we
  // recompute the order ensuring to have valid indexes before to sort
  // Create a mapping of original numbers to new numbers
  int new_index = 0;
  std::unordered_map<int, int> mapping;
  std::vector<int> sorted_order = order;   // Sort the vector temporarily to get a consistent order for missing numbers
  std::sort(sorted_order.begin(), sorted_order.end());
  for (int num : sorted_order) { if (mapping.find(num) == mapping.end()) { mapping[num] = new_index++; }} // Assign new indices to existing numbers
  for (int& num : order) num = mapping[num]; // Replace elements in the original vector with new indices

  // Sort the data in the stage
  for (auto&& stage : pipeline) stage->sort(order);
}

void Engine::clear(bool last)
{
  // Cleanup: every stage is cleared whatever the others do, and nothing leaves this function.
  // ~Engine() calls it, while an exception unwinds the stack too. A stage reports what it could
  // not close in a warning: an output is finished by write() or by finish(), never here.
  for (auto&& stage : pipeline)
  {
    try
    {
      stage->clear(last);
    }
    catch (...)
    {
    }
  }
}

void Engine::clean()
{
  if (!point_cloud_ownership_transfered) delete las;
  header = nullptr;
  point = nullptr;
  las = nullptr;
}

#ifdef USING_R
SEXP Engine::to_R()
{
  SEXP ans = PROTECT(Rf_allocVector(VECSXP, pipeline.size()));
  SEXP names = PROTECT(Rf_allocVector(STRSXP, pipeline.size()));
  int i = 0;
  for (auto&& stage : pipeline)
  {
    SET_STRING_ELT(names, i, Rf_mkChar(stage->get_name().c_str()));
    SET_VECTOR_ELT(ans, i, stage->to_R());
    i++;
  }
  Rf_setAttrib(ans, R_NamesSymbol, names);
  UNPROTECT(2);

  return ans;
}
#endif

nlohmann::json Engine::to_json()
{
  nlohmann::json ans;

  for (auto&& stage : pipeline)
  {
    nlohmann::json res = stage->to_json();
    if (!res.is_null()) ans.push_back(res);
  }

  return ans;
}


/*void Engine::show()
{
  // # nocov start
  #pragma
  print("-------------\n");
  for (auto&& stage : pipeline)
  {
    print("Stage %s: %s at %p\n", stage->get_uid().c_str(), stage->get_name().c_str(), stage.get());
    for (auto con : stage->connections)
    {
      print("  connected to %s at %p\n", con.first.c_str(), con.second);
    }
  }
  print("-------------\n");
  // # nocov end
}*/
