// R
#ifdef USING_R
  #define STRICT_R_HEADERS
  #define R_NO_REMAP 1
  #include <R.h>
  #include <Rinternals.h>

  /*#ifndef _WIN32
    #define CSTACK_DEFNS 1
    #include <Rinterface.h> // R_CStackLimit
  #else
    extern __declspec(dllimport) uintptr_t R_CStackLimit; // C stack limit
  #endif*/
#endif

#include <memory>
#include <vector>
#include <iostream>
#include <fstream>
#include <stdexcept>
#include <atomic>
#include <mutex>

#include "api.h"
#include "openmp.h"
#include "Parallelism.h"
#include "error.h"
#include "print.h"

#include "Engine.h"
#include "FileCollection.h"
#include "RunOptions.h"
#include "ept_partition_gate.h"

#include "DrawflowParser.h"

// The share of the memory the chunks may take. The rest covers what no stage can declare: the
// allocator, the GDAL caches, the interpreter
#define AUTO_CHUNK_SHARE 0.7

#include "nlohmann/json.hpp"

namespace api
{

// What the chunks of a run are sized on. A checkpointed run records it and its resume sizes the
// chunks on the record (see execute_checkpoint()), so the two cannot be computed in two places
AutoChunk auto_chunk(const Engine& pipeline, int concurrent_chunks, unsigned long long memory)
{
  AutoChunk sizing;

  size_t point_size = pipeline.get_catalog()->get_point_size();
  unsigned long long ram = memory;

  if (ram == 0)
  {
    ram = getAvailableRAM()*1000000ull;

    // A container is capped by its cgroup: MemAvailable is the host's free memory and overstates it
    unsigned long long limit = getMemoryLimit()*1000000ull;
    if (limit > 0 && limit < ram) ram = limit;
  }

  sizing.memory_known = ram > 0;
  if (point_size == 0 || ram == 0) return sizing;

  // A streamable pipeline never holds the point cloud
  sizing.bytes_per_point = pipeline.memory_per_point();
  if (!pipeline.is_streamable()) sizing.bytes_per_point += point_size;
  sizing.bytes_per_area = pipeline.memory_per_area();
  sizing.budget = AUTO_CHUNK_SHARE*(double)ram/MAX(1, concurrent_chunks);
  sizing.sized = true;

  return sizing;
}

bool resolve_independent_files(const nlohmann::json& processing_options, nlohmann::json& build_catalog)
{
  bool independent_files = processing_options.value("independent_files",
      run_options::catalog<bool>(build_catalog, "independent_files"));
  build_catalog["independent_files"] = independent_files;

  const std::string refused = !independent_files ? std::string() : run_options::independent_files_refusal(
      run_options::processing<double>(processing_options, "buffer"), run_options::processing<double>(processing_options, "chunk"));
  if (!refused.empty())
  {
    last_error = refused;
    return false;
  }

  return true;
}

ReturnType execute(const std::string& config_file)
{
  // Open the JSON file
  std::ifstream fjson(config_file);
  if (!fjson.is_open())
  {
    #ifdef USING_R
      throw std::runtime_error("Could not open the json file containing the pipeline");
    #elif defined(USING_PYTHON)
      eprint("Could not open the json file containing the pipeline");
      return std::make_pair(false, nlohmann::json{});
    #else
      eprint("Could not open the json file containing the pipeline");
      return false;
    #endif
  }

  nlohmann::json json;
  fjson >> json;

  // The json file is maybe a file produce by Drawflow. It must be converted into something
  // understandable by lasR. This is an experimental layer of compatibility for:
  // https://github.com/r-lidar-lab/lasRui
  if (json.contains("drawflow"))
  {
    json = DrawflowParser::parse(json);
  }

  // The JSON file is made of the processing options and the pipeline
  nlohmann::json processing_options = json["processing"];
  nlohmann::json json_pipeline = json["pipeline"];

  // The defaults of the processing options are declared in RunOptions.h, where the plan of a
  // pipeline finds them too
  if (!run_options::processing<std::string>(processing_options, "checkpoint").empty())
    return execute_checkpoint(json);
  const std::string resume_refused = run_options::resume_refusal(processing_options);
  if (!resume_refused.empty())
    throw std::invalid_argument(resume_refused);

  // Parse the processing options
  std::vector<int> ncpu = get_vector<int>(processing_options["ncores"]);
  if (ncpu.size() == 0) ncpu.push_back(std::ceil((float)omp_get_num_threads()/2));
  std::string strategy = run_options::processing<std::string>(processing_options, "strategy");
  bool progrss = run_options::processing<bool>(processing_options, "progress");
  bool verbose = run_options::processing<bool>(processing_options, "verbose");

  // Optional log files
  std::string progress_file = run_options::processing<std::string>(processing_options, "progress_file");
  std::string log_file = run_options::processing<std::string>(processing_options, "log_file");
  std::string profile_file = run_options::processing<std::string>(processing_options, "profile_file");

  // Log file: is opened once for the time of the processing and we append content to log
  // informations
  FILE* flog = NULL;
  if (!log_file.empty())
  {
    flog = fopen(log_file.c_str(), "w");
    if (flog == NULL) throw std::runtime_error("Failed to open log file");
  }

  // Progress file: is opened and closed each time we update the main progress bar
  auto write_progress = [](const std::string& filename, float percent)
  {
    if (filename.empty()) return;
    std::ofstream f(filename, std::ios::trunc); // overwrite
    if (!f) throw std::runtime_error("Cannot open progress file: " + filename);
    f<< percent*100;
    return;
  };

  // Profile file: is handled by the Engine to benchmark proccessing times.

  // build_catalog() has been added at R level because there are some subtleties to handle LAS
  // and FileCollection object from lidR. If build_catalog is missing: add it because we are using
  // an API that is not R.
  // TODO: I don't know if these lines of code are still useful and relevant since v0.17 with the new
  // C++ API. `build_catalog` is added by the C++ API. Maybe for lasRui?? Not sure!!
  if (json_pipeline.empty() || json_pipeline[0]["algoname"] != "build_catalog")
  {
    nlohmann::json build_catalog = {
      {"algoname", "build_catalog"},
      {"files", run_options::processing<nlohmann::json>(processing_options, "files")},
      {"buffer", run_options::processing<double>(processing_options, "buffer")},
      {"uid", "6275696c645f636174616c6f67"},
      {"output", ""},
      {"filter", ""}
    };
    json_pipeline.insert(json_pipeline.begin(), build_catalog);
  }

  if (!resolve_independent_files(processing_options, json_pipeline[0]))
  {
    if (flog) fclose(flog);
    throw std::invalid_argument(last_error);
  }

  // Check some multithreading stuff
  if (ncpu[0] > available_threads())
  {
    warning("Number of cores requested %d but only %d available\n", ncpu[0], available_threads());
    ncpu[0] = available_threads();
  }
  int ncpu_outer_loop = 1; // concurrent files
  int ncpu_inner_loops = 1; // concurrent points
  if (strategy == "concurrent-points") ncpu_inner_loops = ncpu[0];
  if (strategy == "concurrent-files") ncpu_outer_loop = ncpu[0];
  if (strategy == "nested")
  {
    if (ncpu.size() < 2) throw "Using nested strategy requires an array of two numbers in 'ncores'";

    ncpu_outer_loop = ncpu[0];
    ncpu_inner_loops = ncpu[1];
  }
  fold_parallelism_without_openmp(ncpu_outer_loop, ncpu_inner_loops);
  if (ncpu_outer_loop > 1 && ncpu_inner_loops > 1) omp_set_max_active_levels(2); // nested

  //#ifdef USING_R
  //uintptr_t original_CStackLimit = R_CStackLimit;
  //#endif

    Engine pipeline;

    if (!pipeline.parse(json_pipeline, progrss))
    {
      throw std::runtime_error(last_error);
    }

    bool use_rcapi = pipeline.use_rcapi();
    bool is_parallelized = pipeline.is_parallelized();      // concurrent-points
    bool is_parallelizable = pipeline.is_parallelizable();  // concurrent-files

    FileCollection* lascatalog = pipeline.get_catalog(); // the pipeline owns the catalog

    // Split one EPT endpoint into octree cells first, so concurrent files read it in parallel,
    // provided no stage can tell these cells from the chunks the user asked for.
    // The memory budget below then splits any cell, or any other query, that is still too large
    // for a chunk: its tiles keep the strict ownership of the cell they come from.
    if (api_internal::should_auto_partition_ept(
            lascatalog->get_format(), is_parallelizable,
            use_rcapi, ncpu_outer_loop, pipeline.is_chunk_agnostic()))
    {
      int target = api_internal::default_ept_auto_partitions;
      if (const char* env = getenv("LASR_EPT_PARTITIONS")) {
        int parsed = 0;
        try { parsed = std::stoi(env); } catch (...) { parsed = 0; }
        if (parsed > 0 && parsed <= 4096) {
          target = parsed;
        } else {
          warning("Ignoring invalid LASR_EPT_PARTITIONS=%s (must be 1..4096)\n", env);
        }
      }
      if (!lascatalog->partition_ept(target))
        throw std::runtime_error(last_error);
    }

    // The chunks held at once are the concurrent files. A concurrent-points run holds one
    AutoChunk sizing = auto_chunk(pipeline, ncpu_outer_loop);
    if (lascatalog->get_independent_files())
    {
      // One job per file: the memory does not size the chunks, a file is held whole
      log(flog, verbose, "  Chunks not sized: independent files\n");
    }
    else if (sizing.sized)
    {
      log(flog, verbose, "  Memory per chunk: %.0lf MB\n", sizing.budget/1e6);
      log(flog, verbose, "  Memory per point: %.0lf bytes\n", sizing.bytes_per_point);
      log(flog, verbose, "  Memory per m2: %.1lf bytes\n", sizing.bytes_per_area);

      if (!lascatalog->set_auto_chunk(sizing.budget, sizing.bytes_per_point, sizing.bytes_per_area)) throw std::runtime_error(last_error);
    }
    else
    {
      log(flog, verbose, "  Chunks not sized: %s unknown\n", sizing.memory_known ? "point size" : "available RAM");
    }

    int n = lascatalog->get_number_chunks();

    int constraint = adjust_parallelism(ncpu_outer_loop, ncpu_inner_loops, n,
                                        is_parallelized, is_parallelizable, use_rcapi);
    if (constraint == 1)
      warning("This pipeline is not parallizable using 'concurrent-files' strategy.\n");
    else if (constraint == 2)
      warning("This pipeline is not parallizable using 'concurrent-files' strategy because of stage(s) that imply injected R code\n");

    pipeline.set_verbose(verbose);
    pipeline.set_ncpu(ncpu_inner_loops);
    pipeline.set_ncpu_concurrent_files(ncpu_outer_loop);

    log(flog, verbose, "File processing options:\n");
    log(flog, verbose, "  Read points: %s\n", pipeline.need_points() ? "true" : "false");
    log(flog, verbose, "  Streamable: %s\n", pipeline.is_streamable() ? "true" : "false");
    log(flog, verbose, "  Buffer: %.1lf\n", pipeline.need_buffer());
    log(flog, verbose, "  Concurrent files: %d\n", ncpu_outer_loop);
    log(flog, verbose, "  Concurrent points: %d\n", ncpu_inner_loops);
    log(flog, verbose, "  Chunks: %d\n", n);
    log(flog, verbose, "\n");

    // Initialize progress bars
    Progress progress;
    progress.set_prefix("Overall");
    progress.set_total(n);
    progress.set_display(progrss);
    progress.set_ncpu(ncpu_outer_loop);
    progress.create_subprocess();

    pipeline.set_progress(&progress);

    // Pre-run processes the FileCollection
    // write_vpc() and write_lax() are the only stage that can processed the FileCollection
    if (!pipeline.pre_run())
    {
      throw std::runtime_error(last_error);
    }

    progress.show();

    std::atomic<bool> failure(false);
    std::mutex error_mutex;
    std::string worker_error;
    auto record_failure = [&]()
    {
      std::lock_guard<std::mutex> guard(error_mutex);
      if (!failure.exchange(true)) worker_error = last_error;
    };
    int k = 0;

    #pragma omp parallel num_threads(ncpu_outer_loop)
    {
      try
      {
        // We need a copy of the pipeline. The copy constructor of the pipeline and stages
        // ensure that shared resources are protected (such as connections to output files)
        // and private data are copied.
        Engine private_pipeline(pipeline);

        #pragma omp for schedule(dynamic)
        for (int i = 0 ; i < n ; ++i)
        {
          // We cannot exit a parallel loop easily. Instead we can rather run the loop until the end
          // skipping the processing
          if (failure) continue;
          if (progress.interrupted()) continue;

          // We query the chunk i (thread safe)
          Chunk chunk;
          if (!lascatalog->get_chunk(i, chunk))
          {
            record_failure();
            continue;
          }

          // chunk.is_empty() is a special case when processing with a query that fall outside the
          // collection of files. This fixes #161 and prevent a failure when only a warning is necessary
          //
          // !chunk.process: the chunk is not flagged "process", it is a file that is only used as buffer
          // we can skip the processing. This is a compatibility mode for lidR and LAScatalog. How
          // to assign the flag is not documented. This is not part of public tools. By default they
          // are all flagged for processing
          if (chunk.is_empty() || !chunk.process)
          {
            #pragma omp critical (progressupdate)
            {
              k++;
              progress.update(k, true);
              progress.show();
              write_progress(progress_file, progress.get_percentage());
            }

            if (chunk.is_empty())
              log(flog, verbose, "Processing chunk %d/%d: empty chunk skipped\n", i+1, n);
            else
              log(flog, verbose, "Chunk %d is flagged for not being processed. Skipped.\n", i+1);

            continue;
          }

          log(flog, verbose, "Processing chunk %d/%d in thread %d: %s\n", i+1, n, omp_get_thread_num(), chunk.name.c_str()); // # nocov

          // An exception must not leave an iteration of an 'omp for' loop (std::terminate()): LASlib
          // throws its errors (std::runtime_error), lasR may throw std::string.
          try
          {
            // set_chunk() initialize the region we are working with which is a sub-part of the
            // overall processed region
            if (!private_pipeline.set_chunk(chunk))
            {
              record_failure();
              continue;
            }

            // run() does execute the pipeline. This is encapsulated but at the end each stage
            // is supposed to contains the data for the current chunk and optionally write the
            // result into a file
            if (!private_pipeline.run())
            {
              record_failure();
              continue;
            }
          }
          catch (const std::exception& e)
          {
            last_error = e.what(); // thread_local: record_failure() keeps the first one
            log(flog, verbose, "ERROR: %s\n", e.what());
            record_failure();
            continue;
          }
          catch (const std::string& e)
          {
            last_error = e;
            log(flog, verbose, "ERROR: %s\n", e.c_str());
            record_failure();
            continue;
          }

          #pragma omp critical (progressupdate)
          {
            k++;
            progress.update(k, true);
            progress.show();
            write_progress(progress_file, progress.get_percentage());
          }

          log(flog, verbose, "Chunk %d completed\n", i+1);
        }

        // We are outside the main loop. The outputs shared by all the chunks (a merged file) are
        // finished here, once, if every chunk succeeded: a failure to finish one is the error of
        // the run. Then we can clear the pipeline with last = true, which is cleanup only: it
        // closes what is left after a failure as it is, and never throws.
        if (!failure && !private_pipeline.finish()) record_failure();
        private_pipeline.clear(true);

        // We have multiple pipelines and each processed some chunks and each have a partial
        // output. We reduce in the main pipeline. To preserve the ordering of the output we
        // need to call sort() outside the parallel region later (L314)
        #pragma omp critical
        {
          pipeline.merge(private_pipeline);
        }
      }
      catch (std::string e)
      {
        last_error = e;
        log(flog, verbose, "ERROR: %s\n", last_error.c_str());
        record_failure();
      }
      catch (const std::exception& e)
      {
        // Without this catch an exception (std::bad_alloc, for example) would tear down the
        // worker thread without setting failure.
        last_error = e.what();
        log(flog, verbose, "ERROR: %s\n", last_error.c_str());
        record_failure();
      }
    }

    // A GDAL file shared by all the chunks is held by every private pipeline: the last one to let
    // go of it finishes it, the main pipeline, now that they are gone.
    if (!failure && !pipeline.finish()) record_failure();

    // We are no longer in the parallel region we can return to R by allocating safely
    // some R memory
    //#ifdef USING_R
    //R_CStackLimit = original_CStackLimit;
    //#endif

    // The worker threads only queue their messages and the main thread prints them when it prints
    // one of its own. It may not print anything from here (no progress bar, not verbose): print
    // what is left now, or it would only show up with the next message of a later run.
    flush_messages();

    progress.done(true);

    // closing log files
    if (flog)
    {
      fclose(flog);
      flog = NULL;
    }

    if (failure)
    {
      throw std::runtime_error(worker_error);
    }

    pipeline.sort();

    pipeline.profiler.write(profile_file);

    #ifdef USING_R
        return pipeline.to_R();
    #elif defined(USING_PYTHON)
        nlohmann::json ans = pipeline.to_json();
        return std::make_pair(true, ans); // For Python, return rich results directly
    #else
        // Placeholder with no real implementation yet.
        nlohmann::json ans = pipeline.to_json();
        if (!ans.empty()) {
            std::cout << ans.dump(4) << std::endl;
        }
        return true;
    #endif
}


PipelineInfo pipeline_info(const std::string& config_file)
{
  std::ifstream fjson(config_file);
  if (!fjson.is_open())
  {
    throw std::runtime_error("Could not open the json file containing the pipeline");
  }

  nlohmann::json json;
  fjson >> json;

  nlohmann::json json_pipeline = json["pipeline"];
  Engine pipeline;
  if (!pipeline.parse(json_pipeline))
  {
    throw std::runtime_error(last_error);
  }

  PipelineInfo info;
  info.streamable      = pipeline.is_streamable();
  info.read_points     = pipeline.need_points();
  info.buffer          = pipeline.need_buffer();
  info.parallelizable  = pipeline.is_parallelizable();
  info.parallelized    = pipeline.is_parallelized();
  info.use_rcapi       = pipeline.use_rcapi();

  return info;
}


} // namespace api
