#include <algorithm>
#include <cctype>
#include <functional>
#include <limits>
#include <cmath>
#include <map>
#include <unordered_map>

#include "Engine.h"
#include "FileCollection.h"
#include "RunOptions.h"

#include "addattribute.h"
#include "addrgb.h"
#include "boundaries.h"
#include "breakif.h"
#include "csf.h"
#include "edit.h"
#include "filter.h"
#include "focal.h"
#include "info.h"
#include "ipf.h"
#include "ivf.h"
#include "keeplatest.h"
#include "loadmatrix.h"
#include "loadraster.h"
#include "localmaximum.h"
#include "multichm.h"
#include "nnmetrics.h"
#include "nothing.h"
#include "ptd.h"
#include "pitfill.h"
#include "randomwalker.h"
#include "rasterize.h"
#include "sampling.h"
#include "spikefree.h"
#include "readlas.h"
#include "readpcd.h"
#include "readept.h"
#include "readmixed.h"
#include "regiongrowing.h"
#include "setcrs.h"
#include "sor.h"
#include "sort.h"
#include "summary.h"
#include "svd.h"
#include "triangulate.h"
#include "transformwith.h"
#include "transformcrs.h"
#include "writelas.h"
#include "writelax.h"
#include "writevpc.h"
#include "writepcd.h"

// If compiled as an R package include R's header, special R stages and helper functions
#ifdef USING_R

#define R_NO_REMAP 1
#include <R.h>
#include <Rinternals.h>

#include "aggregate.h"
#include "callback.h"
#include "readdataframe.h"
#include "xptr.h"

static SEXP get_element(SEXP list, const char *str)
{
  SEXP elmt = R_NilValue;
  SEXP names = Rf_getAttrib(list, R_NamesSymbol);
  for (int i = 0 ; i < Rf_length(list) ; i++) { if(strcmp(CHAR(STRING_ELT(names, i)), str) == 0)  { elmt = VECTOR_ELT(list, i); break; }}
  if (Rf_isNull(elmt)) throw std::string("element '") + str +  "' not found"; // # nocov
  return elmt;
}
#elif defined(USING_PYTHON)
#include "callback.h"
#endif

template <typename T>
static std::unique_ptr<Stage> create_instance()
{
  return std::make_unique<T>();
}

// With independent files every file is a job named after its file, and an output path replaces
// its '*' by that name. Two jobs with the same name would write the same file: the second one
// overwrites the first, or both write it at once when the files are processed concurrently.
// `jobs` holds the name and the file of each job that is processed. Static, and not tied to a
// collection, because the plan of a pipeline asks it of inputs it does not open.
std::string Engine::same_output_refusal(const nlohmann::json& stages, const std::vector<std::pair<std::string, std::string>>& jobs)
{
  for (const auto& stage : stages)
  {
    std::string output = stage.value("output", "");
    size_t pos = output.find('*');
    if (pos == std::string::npos) continue;

    std::unordered_map<std::string, std::string> seen;

    for (const auto& job : jobs)
    {
      std::string key = job.first;
      #if defined(_WIN32) || defined(__APPLE__)
      // The file systems these platforms use by default do not tell 'Tile' from 'tile'
      std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
      #endif

      auto res = seen.emplace(key, job.second);
      if (!res.second)
      {
        const std::string& first = res.first->second;
        const std::string& second = job.second;

        std::string refusal = "independent_files: '" + first + "' and '" + second + "' would both write '" + output.replace(pos, 1, job.first) + "'. ";
        if (is_ept_endpoint(first) && is_ept_endpoint(second))
          refusal += "Every EPT endpoint is named 'ept': use an output path without '*' or process the endpoints separately";
        else
          refusal += "Give the input files distinct names or use an output path without '*'";
        return refusal;
      }
    }

    // The names are the same for every output: one output with '*' tells for all
    break;
  }

  return "";
}

// Every stage the parser accepts, by its 'algoname'. A stage with a function is built from it. A
// stage without one is built by its own branch of Engine::parse(), which is only reached for a name
// listed here: the list is what Engine::stage_names() reports, and no stage can be parsed without
// being on it.
static const std::map<std::string, std::function<std::unique_ptr<Stage>()>>& stage_registry()
{
  static const std::map<std::string, std::function<std::unique_ptr<Stage>()>> registry =
  {
    {"add_attribute",        create_instance<LASRaddattribute>},
    {"add_rgb",              create_instance<LASRaddrgb>},
    {"build_catalog",        nullptr},
    {"classify_with_csf",    create_instance<LASRcsf>},
    {"classify_with_ptd",    create_instance<LASRptd>},
    {"classify_with_ipf",    create_instance<LASRipf>},
    {"classify_with_ivf",    create_instance<LASRivf>},
    {"classify_with_sor",    create_instance<LASRsor>},
    {"edit_attribute",       create_instance<LASRedit>},
    {"filter",               create_instance<LASRfilter>},
    {"filter_grid",          create_instance<LASRfiltergrid>},
    {"focal",                create_instance<LASRfocal>},
    {"hulls",                create_instance<LASRboundaries>},
    {"info",                 create_instance<LASRinfo>},
    {"keep_attributes",      create_instance<LASRremoveattributes>},
    {"keep_latest",          create_instance<LASRkeeplatest>},
    {"load_matrix",          create_instance<LASRloadmatrix>},
    {"load_raster",          create_instance<LASRloadraster>},
    {"local_maximum",        create_instance<LASRlocalmaximum>},
    {"multichm",             create_instance<LASRmultichm>},
    {"neighborhood_metrics", create_instance<LASRnnmetrics>},
    {"nothing",              create_instance<LASRnothing>},
    {"pit_fill",             create_instance<LASRpitfill>},
    {"random_walker",        nullptr},
    {"rasterize",            create_instance<LASRrasterize>},
    {"reader",               nullptr},
    {"region_growing",       nullptr},
    {"remove_attribute",     create_instance<LASRremoveattributes>},
    {"remove_attributes",    create_instance<LASRremoveattributes>},
    {"remove_rgb",           create_instance<LASRremovergb>},
    {"sampling_pixel",       create_instance<LASRsamplingpixels>},
    {"sampling_poisson",     create_instance<LASRsamplingpoisson>},
    {"sampling_voxel",       create_instance<LASRsamplingvoxels>},
    {"spikefree",            create_instance<LASRspikefree>},
    {"set_crs",              create_instance<LASRsetcrs>},
    {"sort",                 create_instance<LASRsort>},
    {"stop_if",              nullptr},
    {"summarise",            create_instance<LASRsummary>},
    {"svd",                  create_instance<LASRsvd>},
    {"transform_with",       create_instance<LASRtransformwith>},
    {"transform_crs",        create_instance<LASRtransformcrs>},
    {"triangulate",          create_instance<LASRtriangulate>},
    {"write_las",            create_instance<LASRlaswriter>},
    {"write_lax",            nullptr},
    {"write_vpc",            create_instance<LASRvpcwriter>},
    {"write_pcd",            create_instance<LASRpcdwriter>}
    #ifdef USING_R
    ,{"aggregate",           create_instance<LASRaggregate>},
    {"callback",             create_instance<LASRcallback>},
    {"xptr",                 create_instance<LASRxptr>}
    #elif defined(USING_PYTHON)
    ,{"callback",            create_instance<LASRcallback>}
    #endif
  };

  return registry;
}

std::vector<std::string> Engine::stage_names()
{
  std::vector<std::string> names;
  for (const auto& entry : stage_registry()) names.push_back(entry.first);
  return names;
}

static bool inspection_extent_valid(double xmin, double ymin, double xmax, double ymax)
{
  return std::isfinite(xmin) && std::isfinite(ymin) &&
         std::isfinite(xmax) && std::isfinite(ymax) &&
         xmin <= xmax && ymin <= ymax;
}

static bool inspection_grid_valid(double xmin, double ymin, double xmax, double ymax, double res)
{
  if (!std::isfinite(res) || res <= 0) return false;

  // Mirror Grid's rounding using doubles before it converts dimensions to int.
  double left = std::round((xmin - 0.5 * res) / res) * res;
  double right = std::round((xmax - 0.5 * res) / res) * res + res;
  double bottom = std::round((ymin - 0.5 * res) / res) * res;
  double top = std::round((ymax - 0.5 * res) / res) * res + res;
  double ncols = std::round((right - left) / res);
  double nrows = std::round((top - bottom) / res);
  double cells = nrows * ncols;
  return std::isfinite(ncols) && std::isfinite(nrows) && std::isfinite(cells) &&
         ncols >= 1 && nrows >= 1 && cells <= std::numeric_limits<int>::max();
}

bool Engine::parse(const nlohmann::json& json, bool progress, bool inspection)
{
  this->inspection = inspection;
  if (inspection)
  {
    clean();
    catalog.reset();
    buffer = 0;
    chunk_size = 0;
    point_cloud_ownership_transfered = false;
  }

  int num_stages = json.size();

  // This is the extent of the coverage.
  // We don't know it yet. We need to parse a reader first
  double xmin = 0;
  double ymin = 0;
  double xmax = 0;
  double ymax = 0;

  bool reader = false;
  bool indexer = false;
  independent_files = false;

  // Tracks the CRS as it flows through the stages while parsing. It is needed so that
  // stages whose get_extent() depends on the CRS (e.g. transform_crs, which reprojects
  // the coverage extent) can be resolved before the extent is propagated downstream.
  CRS parse_crs;

  parsed = false;
  pipeline.clear();

  const auto& registry = stage_registry();

  std::string current_stage;

  try
  {
    for (auto& [key, stage] : json.items())
    {
      std::string name = stage.at("algoname");
      current_stage = name;
      std::string uid = stage.value("uid", "xxx-xxx");

      if (name == "reader_las") name = "reader"; // for backward compatibility with Drawflow

      auto iter = registry.find(name);
      if (iter == registry.end())
      {
        last_error = "Unsupported stage: " + std::string(name.c_str()); // # nocov
        return false; // # nocov
      }

      // keep_latest resolves the acquisitions that meet in a chunk. Independent files never meet:
      // it would silently keep every acquisition
      if (independent_files && name == "keep_latest")
      {
        last_error = "keep_latest compares the acquisitions that share a chunk and cannot be combined with independent_files, which reads each file alone";
        return false;
      }

      if (iter->second)
      {
        pipeline.push_back(iter->second());

        if (name == "xptr") point_cloud_ownership_transfered = true;
      }
      else if (name == "build_catalog")
      {
        // This stage is a placeholder stage added at the R level to carry the file paths and processing options
        // it adds no stage in the pipeline

        // This is the buffer provided by the user. The actual buffer may be larger
        // depending on the stages in the pipeline. User may provide 0 or 5 but the triangulation
        // stage tells us 50.
        // What an option is worth when the stage does not give it is declared in RunOptions.h
        buffer = run_options::catalog<double>(stage, "buffer");
        chunk_size = run_options::catalog<double>(stage, "chunk");
        independent_files = run_options::catalog<bool>(stage, "independent_files");
        std::string type = run_options::catalog<std::string>(stage, "type");

        const std::string refused = independent_files ? run_options::independent_files_refusal(buffer, chunk_size) : std::string();
        if (!refused.empty())
        {
          last_error = refused;
          return false;
        }
        if (independent_files && type != "files")
        {
          last_error = "independent_files requires file input";
          return false;
        }

        if (type == "files" && inspection && !stage.contains("files"))
        {
          // The plan of a pipeline does not open remote files or EPT endpoints, and can be asked
          // without any input. It then hands the catalog over without its files: there is no
          // collection, and what the catalog says of the run (independent files) holds for the
          // stages that follow as it does at execution
        }
        // We are processing some files. Otherwise with have a compatibility layer
        // with lidR to process LAS objects
        else if (type == "files")
        {
          std::vector<std::string> files = get_vector<std::string>(stage.at("files"));

          catalog = std::make_shared<FileCollection>();
          if (!catalog->read(files, progress, inspection))
          {
            if (!inspection || last_error.rfind("Inspection metadata unavailable:", 0) != 0)
              last_error = "In the parser while reading the file collection: " + last_error; // # nocov
            return false; // # nocov
          }
          catalog->set_independent_files(independent_files);

          if (stage.contains("noprocess"))
          {
            std::vector<bool> noproces = stage.at("noprocess");
            if (!catalog->set_noprocess(noproces))
            {
              last_error = "In the parser while reading the file collection: " + last_error; // # nocov
              return false; // # nocov
            }
          }

          // The catalog read all the files, we now know the extent of the coverage
          if (!inspection || catalog->has_complete_bounds())
          {
            xmin = catalog->get_xmin();
            ymin = catalog->get_ymin();
            xmax = catalog->get_xmax();
            ymax = catalog->get_ymax();
          }
        }
        #ifdef USING_R
        else if (type == "dataframe")
        {
          std::string address_dataframe_str = stage.at("dataframe");
          SEXP dataframe = string_address_to_sexp(address_dataframe_str);

          std::string wkt = stage.at("crs");

          if (inspection)
          {
            if (TYPEOF(dataframe) != VECSXP || Rf_xlength(dataframe) < 3)
            {
              last_error = "Dataframe input must contain X, Y and Z coordinate columns";
              return false;
            }
            SEXP names = Rf_getAttrib(dataframe, R_NamesSymbol);
            if (TYPEOF(names) != STRSXP || Rf_xlength(names) != Rf_xlength(dataframe))
            {
              last_error = "Dataframe input must have named columns";
              return false;
            }
            SEXP coordinates[3] = {R_NilValue, R_NilValue, R_NilValue};
            for (R_xlen_t k = 0; k < Rf_xlength(names); ++k)
            {
              if (STRING_ELT(names, k) == NA_STRING) continue;
              std::string name = CHAR(STRING_ELT(names, k));
              int axis = (name == "X") ? 0 : (name == "Y") ? 1 : (name == "Z") ? 2 : -1;
              if (axis < 0) continue;
              if (coordinates[axis] != R_NilValue)
              {
                last_error = "Dataframe coordinate column names must be unique";
                return false;
              }
              coordinates[axis] = VECTOR_ELT(dataframe, k);
            }
            if (TYPEOF(coordinates[0]) != REALSXP || TYPEOF(coordinates[1]) != REALSXP ||
                (TYPEOF(coordinates[2]) != REALSXP && TYPEOF(coordinates[2]) != INTSXP))
            {
              last_error = "Dataframe input requires double X and Y columns and a numeric Z column";
              return false;
            }
            R_xlen_t count = Rf_xlength(coordinates[0]);
            if (count == 0 || count > std::numeric_limits<int>::max())
            {
              last_error = "Dataframe coordinates must have a nonzero supported row count";
              return false;
            }
            for (R_xlen_t k = 0; k < Rf_xlength(dataframe); ++k)
            {
              if (Rf_xlength(VECTOR_ELT(dataframe, k)) != count)
              {
                last_error = "Dataframe columns must have equal lengths";
                return false;
              }
            }
            for (SEXP coordinate : coordinates)
            {
              for (R_xlen_t k = 0; k < count; ++k)
              {
                bool finite = TYPEOF(coordinate) == REALSXP ? std::isfinite(REAL(coordinate)[k]) : INTEGER(coordinate)[k] != NA_INTEGER;
                if (!finite)
                {
                  last_error = "Dataframe coordinates must be finite and nonmissing";
                  return false;
                }
              }
            }
          }

          // Compute the bounding box. We assume that the data.frame has element named X and Y.
          // This is not checked at R level. Anyway get_element() will throw an exception
          SEXP X = get_element(dataframe, "X");
          SEXP Y = get_element(dataframe, "Y");
          xmin = std::numeric_limits<double>::max();
          ymin = std::numeric_limits<double>::max();
          xmax = -std::numeric_limits<double>::max();
          ymax = -std::numeric_limits<double>::max();
          for (int k = 0 ; k < Rf_length(X) ; ++k)
          {
            if (REAL(X)[k] < xmin) xmin = REAL(X)[k];
            if (REAL(Y)[k] < ymin) ymin = REAL(Y)[k];
            if (REAL(X)[k] > xmax) xmax = REAL(X)[k];
            if (REAL(Y)[k] > ymax) ymax = REAL(Y)[k];
          }

          catalog = std::make_shared<FileCollection>();
          catalog->add_dataframe(xmin, ymin, xmax, ymax, Rf_length(X));
          catalog->set_crs(CRS(wkt));
        }
        else if (type == "externalptr")
        {
          std::string address_ptr = stage.at("externalptr");
          SEXP sexplas = string_address_to_sexp(address_ptr);
          las = static_cast<PointCloud*>(R_ExternalPtrAddr(sexplas));
          // Inspection borrows the cloud even if parsing stops before the reader.
          if (inspection) point_cloud_ownership_transfered = true;
          if (las == nullptr)
          {
            last_error = "invalid external pointer";
            return false;
          }
          xmin = las->header->min_x;
          ymin = las->header->min_y;
          xmax = las->header->max_x;
          ymax = las->header->max_y;

          catalog = std::make_shared<FileCollection>();
          catalog->add_xptr(*las->header);
          // The header of the cloud carries the CRS of its points, the one an earlier run set with set_crs()
          // or transform_crs(). Execution takes it from the copy add_xptr() keeps (the CRS of the chunk, which
          // transform_crs() reprojects from). The stages are given it now, as they are given the CRS of a file
          // or of a data.frame, so that what they derive from it while the pipeline is parsed (the extent
          // after transform_crs(), the CRS of the outputs) is what the run gives
          catalog->set_crs(las->header->crs);
        }
        #endif
        else
        {
          last_error = "Internal error: bad build_catalog stage";
          return false;
        }

        // The catalog now carries the source CRS of the whole pipeline.
        if (catalog != nullptr) parse_crs = catalog->get_crs();
      }
      else if (name == "reader")
      {
        // A query reads every file it overlaps. An area of interest comes with the queries of its
        // polygons and is expressed in the CRS of the collection, not of each file. Both are refused
        // before anything is registered in the catalog
        if (independent_files && (stage.contains("xcenter") || stage.contains("xmin") || !stage.value("aoi", std::string()).empty()))
        {
          last_error = "independent_files cannot be combined with spatial-query readers (circles, rectangles, polygons or an area of interest)";
          return false;
        }

        if (reader)
        {
          last_error = "The pipeline can only have a single reader stage";
          return false;
        }
        reader = true;

        if (catalog != nullptr)
        {
          switch(catalog->get_format())
          {
            case LASFILE:
            {
              auto v = std::make_unique<LASRlasreader>();
              pipeline.push_back(std::move(v));
              break;
            }
            case PCDFILE:
            {
              auto v = std::make_unique<LASRpcdreader>();
              pipeline.push_back(std::move(v));
              break;
            }
            case EPTFILE:
            {
              auto v = std::make_unique<LASReptreader>();
              pipeline.push_back(std::move(v));
              break;
            }
            case MIXEDFILE:
            {
              auto v = std::make_unique<LASRmixedreader>();
              pipeline.push_back(std::move(v));
              break;
            }
            #ifdef USING_R
            case DATAFRAME:
            {
              auto v = std::make_unique<LASRdataframereader>();
              pipeline.push_back(std::move(v));
              break;
            }
            case XPTR:
            {
              std::string address_ptr = stage.at("externalptr");
              SEXP sexplas = string_address_to_sexp(address_ptr);
              las = static_cast<PointCloud*>(R_ExternalPtrAddr(sexplas));
              if (las == nullptr)
              {
                last_error = "invalid external pointer";
                return false;
              }
              auto v = std::make_unique<LASRreaderxptr>(las);
              pipeline.push_back(std::move(v));
              point_cloud_ownership_transfered = true;
              break;
            }
            #endif
            default:
            {
              last_error = "Invalid catalog";
              return false;
            }
          }

          // The area of interest does not chunk the collection, it clips every chunk. Narrowing the
          // extent to it sizes the outputs on the region that is actually processed
          if (stage.contains("aoi"))
          {
            std::string wkt = stage.at("aoi");

            if (!wkt.empty())
            {
              if (!catalog->set_aoi(wkt)) return false;

              // An inspected collection without complete bounds has no extent to narrow: xmin..ymax
              // are still the placeholder the stages are told not to rely on
              const PolygonShape* shape = catalog->get_aoi();
              if ((!inspection || catalog->has_complete_bounds()) && shape->intersects(xmin, ymin, xmax, ymax))
              {
                xmin = MAX(xmin, shape->xmin());
                ymin = MAX(ymin, shape->ymin());
                xmax = MIN(xmax, shape->xmax());
                ymax = MIN(ymax, shape->ymax());
              }
            }
          }

          double temp_xmin = std::numeric_limits<double>::max();
          double temp_ymin = std::numeric_limits<double>::max();
          double temp_xmax = std::numeric_limits<double>::lowest();
          double temp_ymax = std::numeric_limits<double>::lowest();

          bool has_valid_query = false;

          if (stage.contains("xcenter"))
          {
            std::vector<double> xcenter = get_vector<double>(stage["xcenter"]);
            std::vector<double> ycenter = get_vector<double>(stage["ycenter"]);
            std::vector<double> radius  = get_vector<double>(stage["radius"]);

            for (size_t j = 0; j < xcenter.size(); ++j)
            {
              double x = xcenter[j];
              double y = ycenter[j];
              double r = radius[j];

              double qminx = x - r;
              double qminy = y - r;
              double qmaxx = x + r;
              double qmaxy = y + r;

              // Adding the query even if it is an invalid query outside the point cloud coverage.
              // The engine will take care of invalid queries.
              catalog->add_query(x, y, r);

              // Check if the query box intersects the original bbox
              bool intersects = !(qmaxx < xmin || qminx > xmax || qmaxy < ymin || qminy > ymax);
              if (!intersects) continue;

              // Clamp to original bounding box and accumulate for temp bbox
              temp_xmin = std::min(temp_xmin, std::max(qminx, xmin));
              temp_ymin = std::min(temp_ymin, std::max(qminy, ymin));
              temp_xmax = std::max(temp_xmax, std::min(qmaxx, xmax));
              temp_ymax = std::max(temp_ymax, std::min(qmaxy, ymax));

              has_valid_query = true;
            }
          }

          if (stage.contains("xmin"))
          {
            std::vector<double> bbxmin = get_vector<double>(stage["xmin"]);
            std::vector<double> bbymin = get_vector<double>(stage["ymin"]);
            std::vector<double> bbxmax = get_vector<double>(stage["xmax"]);
            std::vector<double> bbymax = get_vector<double>(stage["ymax"]);

            for (size_t j = 0; j < bbxmin.size(); ++j)
            {
              double qminx = bbxmin[j];
              double qminy = bbymin[j];
              double qmaxx = bbxmax[j];
              double qmaxy = bbymax[j];

              catalog->add_query(qminx, qminy, qmaxx, qmaxy);

              // Check if the query box intersects the original bbox
              bool intersects = !(qmaxx < xmin || qminx > xmax || qmaxy < ymin || qminy > ymax);
              if (!intersects)  continue;

              // Clamp to original bounding box and accumulate
              temp_xmin = std::min(temp_xmin, std::max(qminx, xmin));
              temp_ymin = std::min(temp_ymin, std::max(qminy, ymin));
              temp_xmax = std::max(temp_xmax, std::min(qmaxx, xmax));
              temp_ymax = std::max(temp_ymax, std::min(qmaxy, ymax));

              has_valid_query = true;
            }
          }

          if (has_valid_query && (!inspection || catalog->has_complete_bounds()))
          {
            xmin = temp_xmin;
            ymin = temp_ymin;
            xmax = temp_xmax;
            ymax = temp_ymax;
          }
        }
        else if (inspection)
        {
          // A reader with no inputs still has meaningful stage capabilities.
          // No file is opened until its execution-only set_chunk() method.
          pipeline.push_back(std::make_unique<LASRlasreader>());
        }
      }
      else if (name  == "random_walker")
      {
        std::string uid1 = stage.at("connect1");
        std::string uid2 = stage.at("connect2");
        auto v = std::make_unique<LASRrandomwalker>();
        bool b1 = v->connect(pipeline, uid1);
        bool b2 = v->connect(pipeline, uid2);
        if (!b1 || !b2) return false;
        pipeline.push_back(std::move(v));
      }
      else if (name  == "region_growing")
      {
        std::string uid1 = stage.at("connect1");
        std::string uid2 = stage.at("connect2");
        auto v = std::make_unique<LASRregiongrowing>();
        bool b1 = v->connect(pipeline, uid1);
        bool b2 = v->connect(pipeline, uid2);
        if (!b1 || !b2) return false;
        pipeline.push_back(std::move(v));
      }
      else if (name == "stop_if")
      {
        std::string condition = stage.at("condition");

        if (condition == "outside_bbox")
        {
          auto v = std::make_unique<LASRbreakoutsidebbox>();
          pipeline.push_back(std::move(v));
        }
        else if (condition == "chunk_id_below")
        {
          auto v = std::make_unique<LASRbreakbeforechunk>();
          pipeline.push_back(std::move(v));
        }
        else
        {
          last_error = "Invalid condition in break_if";
          return false;
        }
      }
      else if (name == "write_lax")
      {
        indexer = true;
        auto v = std::make_unique<LASRlaxwriter>();
        pipeline.push_back(std::move(v));
      }
      else
      {
        last_error = "Unsupported stage: " + std::string(name.c_str()); // # nocov
        return false; // # nocov
      }

      if (pipeline.size() > 0)
      {
        auto& it = pipeline.back();

        it->set_uid(uid);
        it->set_ncpu(ncpu);
        it->set_verbose(verbose);
        it->set_inspection(inspection, catalog && catalog->has_complete_bounds());
        it->set_extent(xmin, ymin, xmax, ymax);

        if (stage.contains("connect"))
        {
          std::string uid = stage.at("connect");
          bool b = it->connect(pipeline, uid);
          if (!b) return false;
        }

        if (inspection)
        {
          if ((name == "reader" || name == "reader_las") && catalog && catalog->get_format() == DATAFRAME)
          {
            const auto accuracy = get_vector<double>(stage.at("accuracy"));
            if (accuracy.size() != 3 || std::any_of(accuracy.begin(), accuracy.end(), [](double value) { return !std::isfinite(value) || value < 0; }))
            {
              last_error = "Dataframe coordinate accuracy must contain three finite nonnegative values";
              return false;
            }
          }

          if (!inspection_extent_valid(xmin, ymin, xmax, ymax))
          {
            last_error = "Invalid input extent for stage " + it->get_name();
            return false;
          }

          if (name == "rasterize" || name == "aggregate" || name == "spikefree")
          {
            double res = (name == "spikefree") ? stage.value("res", 1.0) : stage.at("res").get<double>();
            if (!inspection_grid_valid(xmin, ymin, xmax, ymax, res))
            {
              last_error = "Invalid raster grid in stage " + it->get_name() +
                           ": resolution must be finite and positive, and grid dimensions must fit in an integer";
              return false;
            }
          }
        }

        if (!it->set_parameters(stage))
        {
          last_error = "Invalid parameters in stage " + it->get_name() + ": " + last_error;
          return false;
        }

        if (inspection && (!std::isfinite(it->need_buffer()) || it->need_buffer() < 0))
        {
          last_error = "Invalid required buffer in stage " + it->get_name() + ": buffer must be finite and nonnegative";
          return false;
        }

        // Propagate the CRS so stages that reproject (transform_crs) know their source
        // CRS before their extent is computed and pushed to the next stages. The final
        // CRS assignment (used for outputs) is redone in the second pass below.
        it->set_file_collection(catalog.get());
        it->set_crs(parse_crs);
        parse_crs = it->get_crs();

        it->get_extent(xmin, ymin, xmax, ymax);

        if (inspection && !inspection_extent_valid(xmin, ymin, xmax, ymax))
        {
          last_error = "Invalid output extent from stage " + it->get_name();
          return false;
        }

        // If we intend to actually process the point cloud we check that a reader stage is present if needed
        if (catalog != nullptr && it->need_points() && !reader)
        {
          last_error = "The stage " + it->get_name() + " processes the point cloud but is not preceded by a reader stage";
          return false;
        }
      }
    }

    parsed = true;

    // If catalog == nullptr we did not build a catalog and thus
    // it means that we do not have access to the files. The pipeline is parsed
    // but can't be executed and won't be executed. This happens only in get_pipeline_info()
    // that parses the pipeline in order to know if a buffer is needed or if the pipeline is
    // streamable.
    if (catalog != nullptr || inspection)
    {
      if (catalog != nullptr && !reader)
      {
        last_error = "The pipeline must have a readers stage";
        return false;
      }

      if (catalog != nullptr)
      {
        num_stages--;
        catalog->set_inspection(inspection);
        // We parsed the pipeline so we know if we need a buffer.
        const double effective_buffer = need_buffer();
        if (inspection && (!std::isfinite(effective_buffer) || effective_buffer < 0 ||
            (catalog->has_complete_bounds() &&
             (!std::isfinite(catalog->get_xmin() - effective_buffer) ||
              !std::isfinite(catalog->get_ymin() - effective_buffer) ||
              !std::isfinite(catalog->get_xmax() + effective_buffer) ||
              !std::isfinite(catalog->get_ymax() + effective_buffer)))))
        {
          last_error = "Invalid effective buffer: buffer and expanded input bounds must be finite";
          return false;
        }
        catalog->set_buffer(effective_buffer);
        // Missing metadata must not be replaced by a fabricated chunk grid.
        if ((!inspection || catalog->has_complete_bounds()) && !catalog->set_chunk_size(chunk_size)) return false;
      }

      // One output per independent file needs one name per file. Checked before the loop below
      // creates any output file
      if (catalog != nullptr && catalog->get_independent_files())
      {
        // The jobs are the chunks execute() processes, under the name the writers give their output
        std::vector<std::pair<std::string, std::string>> jobs;
        for (int i = 0 ; i < catalog->get_number_chunks() ; i++)
        {
          Chunk chunk;
          if (!catalog->get_chunk(i, chunk) || chunk.is_empty() || !chunk.process) continue;
          jobs.push_back({chunk.name, chunk.main_files[0]});
        }

        std::string refusal = same_output_refusal(json, jobs);
        if (!refusal.empty())
        {
          last_error = refusal;
          return false;
        }
      }

      // We iterate over all the stage again to assign the filter, the crs and the output file.
      // This is done here because set_output_file() does create a file on disk and we want
      // it to happen only if we plan to actually process something
      CRS current_crs = catalog ? catalog->get_crs() : CRS();
      auto it = pipeline.begin();
      int i = 0;
      for (auto& [key, stage] : json.items())
      {
        // Skip first stage that is build_catalog
        if ((!inspection && i == 0) || (inspection && stage.value("algoname", "") == "build_catalog"))
        {
          i++;
          continue;
        }

        std::vector<std::string> filters;
        if (stage.contains("filter"))
        {
          if (stage["filter"].is_array())
          {
            // If 'filter' is an array of strings, iterate over the array
            for (const auto& item : stage["filter"])
            {
              if (item.is_string()) {
                filters.push_back(item.get<std::string>());
              }
            }
          }
          else
          {
            filters.push_back(stage["filter"].get<std::string>());
          }
        }
        else
        {
          filters.push_back("");
        }

        std::string output = stage.value("output", "");

        if (!inspection && catalog && catalog->file_exists(output))
        {
          last_error = "Cannot override a file used as a source of point-cloud: " + output;
          return false;
        }

        // We set the CRS from the CRS of the catalog but then we get back the CRS. If we have
        // the 'set_crs' stage this updates the CRS assigned to the next stages
        const auto p = it->get();
        p->set_crs(current_crs);
        current_crs = p->get_crs();
        p->set_filter(filters);

        if (auto* eptr = dynamic_cast<LASReptreader*>(p)) {
          eptr->set_ept_indexes(catalog->get_ept_indexes());
        }

        // Create empty files that will be filled later during the processing
        if (!p->set_output_file(output)) return false;

        i++;
        it++;
      }

      // Write lax is the very first stage. Even before read_las. It is called
      // only if needed.
      if (!inspection && catalog && !catalog->check_spatial_index() && !indexer && (catalog->get_format() == LASFILE || catalog->get_format() == MIXEDFILE))
      {
        bool onthefly = catalog->get_number_files() > 1;
        auto v = std::make_unique<LASRlaxwriter>(false, false, onthefly);
        pipeline.push_front(std::move(v));

        if (catalog->is_source_vpc())
          print("Impossible to determine if the point cloud is spatially indexed from this VPC file. Spatial indexing speeds up tile buffering and spatial queries drastically.\nFiles will be indexed on-the-fly if they are not. This may take some extra time now but will speed up everything later.\n");
        else
          print("%d files do not have a spatial index. Spatial indexing speeds up tile buffering and spatial queries drastically.\nFiles will be indexed on-the-fly. This will take some extra time now but will speed up everything later.\n", catalog->get_number_files()-catalog->get_number_indexed_files());
      }
    }
  }
  catch (const std::exception& e)
  {
    last_error = std::string("Error while parsing JSON pipeline in stage '") + current_stage + "': " + e.what();
    return false;
  }

  streamable = is_streamable();
  buffer = MAX(buffer, need_buffer());
  read_payload = need_points();
  parallelizable = is_parallelizable();

  return true;
}
