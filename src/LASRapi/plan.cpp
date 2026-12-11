// Before api.h: the R headers it brings in define macros (length, error) that break <fstream>
#include "LASio.h"
#include "PCDio.h"

#include "api.h"
#include "ept_partition_gate.h"
#include "Engine.h"
#include "FileCollection.h"
#include "GDALdataset.h"
#include "Parallelism.h"
#include "PointFilter.h"
#include "RunOptions.h"
#include "Shape.h"
#include "openmp.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <utility>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace api {
namespace {
using json = nlohmann::json;
namespace fs = std::filesystem;

struct Report
{
  json data = {{"schema_version", 1}, {"status", "incomplete"}, {"valid", nullptr},
               {"scope", "pipeline"}, {"diagnostics", json::array()},
               {"stages", json::array()}, {"inputs", json::array()},
               {"outputs", json::array()}, {"chunks", nullptr},
               {"capabilities", json::object()}, {"processing", json::object()}};
  bool errors = false;
  bool deferred = false;

  void add(const std::string& severity, const std::string& code,
           const std::string& message, int index = 0, const std::string& stage = "",
           const std::string& input = "", const std::string& attribute = "",
           const std::string& option = "")
  {
    json d = {{"severity", severity}, {"code", code}, {"message", message}};
    if (index) d["stage_index"] = index;
    if (!stage.empty()) d["stage"] = stage;
    if (!input.empty()) d["input"] = input;
    if (!attribute.empty()) d["attribute"] = attribute;
    if (!option.empty()) d["option"] = option;
    data["diagnostics"].push_back(d);
    errors |= severity == "error";
    deferred |= severity == "deferred";
  }

  json finish()
  {
    data["status"] = errors ? "invalid" : deferred ? "incomplete" : "valid";
    data["valid"] = errors ? json(false) : deferred ? json(nullptr) : json(true);
    return data;
  }
};

template<typename T> std::vector<T> values(const json& j)
{
  if (j.is_null()) return {};
  if (j.is_array()) return j.get<std::vector<T>>();
  return {j.get<T>()};
}

bool remote(const std::string& path)
{
  return path.find("://") != std::string::npos || path.rfind("/vsi", 0) == 0;
}

std::string path_key(const std::string& name)
{
  if (remote(name)) return name;
  std::error_code ec;
  fs::path p = fs::weakly_canonical(fs::absolute(fs::path(name)), ec);
  if (ec) p = fs::absolute(fs::path(name)).lexically_normal();
  std::string key = p.generic_string();
#ifdef _WIN32
  std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
#endif
  return key;
}

// A path resolved once: its normalized name and, when the file exists, what identifies the file
// under any of its names (two hard links, a name that differs by its case)
struct ResolvedPath
{
  std::string path;
  std::string key;
  bool exists = false;
  bool identified = false;
  std::pair<std::uintmax_t, std::uintmax_t> id = {0, 0};
};

ResolvedPath resolve_path(const std::string& path)
{
  ResolvedPath resolved;
  resolved.path = path;
  resolved.key = path_key(path);
  if (remote(path)) return resolved;
  std::error_code ec;
  resolved.exists = fs::exists(path, ec);
#ifndef _WIN32
  struct stat status;
  if (resolved.exists && stat(path.c_str(), &status) == 0)
  {
    resolved.identified = true;
    resolved.id = {static_cast<std::uintmax_t>(status.st_dev), static_cast<std::uintmax_t>(status.st_ino)};
  }
#endif
  return resolved;
}

// The paths recorded so far, found again under any of their names. A lookup is one search by name
// and one by file identity, whatever the number of paths. Where the platform gives no identity
// (Windows) an existing file is compared with the other existing ones, as every path used to be.
template<typename T> class PathIndex
{
public:
  // The value recorded for this file, null if there is none. `alias` tells a match under another name.
  const T* find(const ResolvedPath& resolved, bool* alias = nullptr) const
  {
    if (alias) *alias = false;
    const auto named = names.find(resolved.key);
    if (named != names.end()) return &named->second;
    if (!resolved.exists) return nullptr;
    if (alias) *alias = true;
    if (resolved.identified)
    {
      const auto same = identities.find(resolved.id);
      return same == identities.end() ? nullptr : &same->second;
    }
    for (const auto& other : unidentified)
    {
      std::error_code ec;
      if (fs::equivalent(fs::path(resolved.path), fs::path(other.first), ec) && !ec) return &other.second;
    }
    return nullptr;
  }

  void add(const ResolvedPath& resolved, const T& value)
  {
    names.emplace(resolved.key, value);
    if (resolved.identified) identities.emplace(resolved.id, value);
    else if (resolved.exists) unidentified.emplace_back(resolved.path, value);
  }

private:
  std::map<std::string, T> names;
  std::map<std::pair<std::uintmax_t, std::uintmax_t>, T> identities;
  std::vector<std::pair<std::string, T>> unidentified;
};

void finite_numbers(const json& j)
{
  if (j.is_number_float() && !std::isfinite(j.get<double>()))
    throw std::invalid_argument("Numeric parameters must be finite");
  if (j.is_structured()) for (const auto& v : j) finite_numbers(v);
}

void nonnegative(const json& obj, const std::string& key, bool positive = false)
{
  if (!obj.contains(key)) return;
  for (const auto& v : values<double>(obj.at(key)))
    if (!std::isfinite(v) || (positive ? v <= 0 : v < 0))
      throw std::invalid_argument(key + (positive ? " must be positive and finite" : " must be nonnegative and finite"));
  if (obj.at(key).is_null()) throw std::invalid_argument(key + " must be numeric");
}

// What the planner has a model for: each stage it can assess, with the options that the model
// accounts for. `algoname`, `uid`, `filter` and `output` are handled for every stage.
//
// The planner describes stages from their declaration, so it can only vouch for what is listed
// here. A stage that Engine::parse() accepts but that has no entry, and an option that is not
// listed for its stage, are named in a `deferred` diagnostic (unmodeled_stage, unmodeled_option):
// what the planner does not know makes a plan `incomplete`, never `valid`. The same holds for the
// processing options. tests/testthat/test-pipeline-plan.R walks Engine::stage_names() against
// this list, so that a stage registered later cannot be planned `valid` by omission.
//
// An option of the run (a processing option, an option of build_catalog) is written in every
// configuration the R and Python API produce, used or not. One the planner has no model for is
// therefore only reported when it is used: left at the value execution takes when the option is
// absent (run_options, where execution reads its defaults) it changes nothing of what is planned.
const std::map<std::string, std::set<std::string>>& stage_models()
{
  static const std::set<std::string> removal = {"name", "names", "keep"};
  static const std::map<std::string, std::set<std::string>> models = {
    {"add_attribute",        {"data_type", "name", "description", "scale", "offset"}},
    {"add_rgb",              {}},
    {"aggregate",            {"res", "window", "nmetrics", "call", "env"}},
    {"build_catalog",        {"type", "files", "buffer", "chunk", "independent_files", "noprocess", "dataframe", "crs", "externalptr"}},
    {"callback",             {"fun", "args", "expose", "drop_buffer", "no_las_update"}},
    {"classify_with_csf",    {"slope_smooth", "class_threshold", "cloth_resolution", "iterations", "time_step", "class"}},
    {"classify_with_ipf",    {"radius", "n", "class"}},
    {"classify_with_ivf",    {"res_x", "res_y", "res_z", "n", "class"}},
    {"classify_with_ptd",    {"distance", "angle", "res", "spacing", "max_iter", "class"}},
    {"classify_with_sor",    {"k", "m", "class"}},
    {"edit_attribute",       {"attribute", "value"}},
    {"filter",               {}},
    {"filter_grid",          {"res", "operator"}},
    {"focal",                {"connect", "size", "fun"}},
    {"hulls",                {"connect"}},
    {"info",                 {}},
    {"keep_attributes",      removal},
    {"keep_latest",          {"res", "window", "use_attribute"}},
    {"load_matrix",          {"matrix", "check"}},
    {"load_raster",          {"file", "band"}},
    {"local_maximum",        {"connect", "ws", "ws_lut", "ws_lut_min", "ws_lut_step", "min_height", "use_attribute", "record_attributes", "store_in_attribute"}},
    {"multichm",             {"res", "ws", "ws_lut", "ws_lut_min", "ws_lut_step", "min_height", "layer_thickness", "dist_2d", "dist_3d", "use_max",
                              "depth_max", "near_2d", "zmin", "zmin_surface", "lit_union", "cover_min", "report"}},
    {"neighborhood_metrics", {"connect", "k", "r", "metrics"}},
    {"nothing",              {"read", "stream", "loop"}},
    {"pit_fill",             {"connect", "lap_size", "thr_lap", "thr_spk", "med_size", "dil_radius"}},
    {"random_walker",        {"connect1", "connect2", "th_tree", "th_cr", "max_cr", "beta"}},
    {"rasterize",            {"connect", "res", "window", "method", "default_value"}},
    {"reader",               {"xmin", "ymin", "xmax", "ymax", "xcenter", "ycenter", "radius", "aoi", "dataframe", "crs", "accuracy", "externalptr"}},
    {"region_growing",       {"connect1", "connect2", "th_tree", "th_seed", "th_cr", "max_cr"}},
    {"remove_attribute",     removal},
    {"remove_attributes",    removal},
    {"remove_rgb",           {}},
    {"sampling_pixel",       {"res", "method", "use_attribute", "shuffle_size"}},
    {"sampling_poisson",     {"distance", "shuffle_size"}},
    {"sampling_voxel",       {"res", "method", "shuffle_size"}},
    {"set_crs",              {"epsg", "wkt"}},
    {"sort",                 {"spatial"}},
    {"spikefree",            {"res", "freeze_distance", "height_buffer"}},
    {"stop_if",              {"condition", "xmin", "ymin", "xmax", "ymax", "index"}},
    {"summarise",            {"zwbin", "iwbin", "metrics"}},
    {"svd",                  {"k", "r", "features", "always_up"}},
    {"transform_crs",        {"epsg", "wkt"}},
    {"transform_with",       {"connect", "operator", "store_in_attribute", "bilinear"}},
    {"triangulate",          {"max_edge", "use_attribute"}},
    {"write_las",            {"keep_buffer", "version", "pdrf", "density", "max_depth"}},
    {"write_lax",            {"embedded", "overwrite"}},
    {"write_pcd",            {"binary"}},
    {"write_vpc",            {"absolute_path", "use_gpstime"}},
    {"xptr",                 {}}
  };
  return models;
}

// The processing options the planner reads or knows to have no effect on what a run does
const std::set<std::string>& processing_models()
{
  static const std::set<std::string> options = {"ncores", "strategy", "buffer", "chunk", "independent_files", "progress", "verbose",
    "log_file", "profile_file", "progress_file", "checkpoint", "resume"};
  return options;
}

// What the planner has no model for in a stage: {"modeled": false} for the stage itself, or the
// options its model does not account for
json model_gaps(const json& s)
{
  static const std::set<std::string> common = {"algoname", "uid", "filter", "output"};
  std::string name = s.at("algoname");
  if (name == "reader_las") name = "reader"; // the parser reads it as a reader
  const auto model = stage_models().find(name);
  json gaps = {{"modeled", model != stage_models().end()}, {"unmodeled_options", json::array()}};
  if (model != stage_models().end())
    for (const auto& option : s.items())
    {
      if (common.count(option.key()) || model->second.count(option.key())) continue;
      // The options of the experimental COPC writer act only when it is switched on (LASio::open()
      // reads them only then; the parser itself refuses a malformed bbox). With it on, the plan
      // does not model the writer: its spill files, its budgets and its refusal of a point outside
      // `bbox` are not assessed, and `experimental_writer` is named once for all of them
      static const std::set<std::string> experimental_copc = {"experimental_writer", "max_extra_depth", "max_points_per_chunk", "bbox"};
      if (name == "write_las" && experimental_copc.count(option.key()))
      {
        const bool on = s.contains("experimental_writer") && s.at("experimental_writer").is_boolean() && s.at("experimental_writer").get<bool>();
        if (!on || option.key() != "experimental_writer") continue;
      }
      // An option of the run that is not used
      if (name == "build_catalog" && run_options::is_default(run_options::catalog_defaults(), option.key(), option.value())) continue;
      gaps["unmodeled_options"].push_back(option.key());
    }
  return gaps;
}

void report_model_gaps(const json& s, int index, Report& report)
{
  const std::string name = s.at("algoname");
  const json gaps = model_gaps(s);
  if (!gaps.at("modeled").get<bool>())
    report.add("deferred", "unmodeled_stage", "Stage '" + name + "' is not modeled by the planner; its requirements, effects on the point cloud and restrictions are not assessed", index, name);
  for (const auto& option : gaps.at("unmodeled_options"))
    report.add("deferred", "unmodeled_option", "Option '" + option.get<std::string>() + "' of stage '" + name + "' is not modeled by the planner; its effect is not assessed", index, name, "", "", option.get<std::string>());
}

bool check_structure(const json& stages, Report& report)
{
  if (!stages.is_array() || stages.empty())
    throw std::invalid_argument("pipeline must be a nonempty array of stages");
  std::map<std::string, int> seen;
  bool catalog = false;
  int index = 0, readers = 0;
  for (const auto& s : stages)
  {
    std::string name = s.at("algoname").get<std::string>();
    if (name == "build_catalog")
    {
      if (catalog || index != 0) throw std::invalid_argument("build_catalog must occur once, before all stages");
      catalog = true;
      report_model_gaps(s, 0, report);
      nonnegative(s, "buffer"); nonnegative(s, "chunk");
      continue;
    }
    ++index;
    const std::string uid = s.at("uid");
    if (uid.empty() || seen.count(uid))
      report.add("error", "duplicate_stage", "Stage identifiers must be nonempty and unique", index, name);
    if (name == "reader" || name == "reader_las") ++readers;
    report_model_gaps(s, index, report);
    for (const auto& key : {"connect", "connect1", "connect2"})
    {
      if (!s.contains(key)) continue;
      std::string connection = s.at(key);
      if (!seen.count(connection))
        report.add("error", "invalid_connection", "Connection must refer to a preceding stage: " + connection, index, name);
    }
    if ((name == "focal" || name == "pit_fill" || name == "transform_with" || name == "neighborhood_metrics") && !s.contains("connect"))
      report.add("error", "missing_connection", "Stage requires a connection to a preceding stage", index, name);
    if ((name == "region_growing" || name == "random_walker") && (!s.contains("connect1") || !s.contains("connect2")))
      report.add("error", "missing_connection", name + " requires raster and local-maximum connections", index, name);
    seen[uid] = index;
    try
    {
      finite_numbers(s);
      for (const auto& key : {"res", "res_x", "res_y", "res_z", "distance", "zwbin", "iwbin", "cloth_resolution", "time_step"}) nonnegative(s, key, true);
      // A window given as a function is passed as ws = 0 with its look-up table, which the stage
      // validates itself in set_parameters()
      const bool variable_window = s.contains("ws_lut") && !s.at("ws_lut").empty();
      nonnegative(s, "ws", !variable_window);
      for (const auto& key : {"window", "r", "k", "size", "radius"}) nonnegative(s, key);
      if (s.contains("k") && (!s["k"].is_number_integer() || s["k"].get<double>() > INT_MAX))
        throw std::invalid_argument("k must be a nonnegative integer within the supported range");
      if (name == "add_attribute")
      {
        static const std::set<std::string> types = {"uchar", "char", "ushort", "short", "uint", "int", "uint64", "int64", "float", "double"};
        if (!types.count(s.at("data_type").get<std::string>())) throw std::invalid_argument("Unsupported attribute data_type");
        if (s.at("name").get<std::string>().empty()) throw std::invalid_argument("Attribute name cannot be empty");
        if (s.contains("scale") && s.at("scale").get<double>() == 0)
          throw std::invalid_argument("Attribute scale must be nonzero");
      }
      if (name == "reader" || name == "reader_las")
      {
        auto query = [&](const std::vector<std::string>& keys)
        {
          bool present = false;
          for (const auto& key : keys) present |= s.contains(key);
          if (!present) return;
          size_t count = 0;
          for (size_t i = 0; i < keys.size(); ++i)
          {
            const auto v = values<double>(s.at(keys[i]));
            if (i == 0) count = v.size();
            if (v.size() != count || !count) throw std::invalid_argument("Reader query vectors must have the same nonzero length");
          }
          if (keys[0] == "xmin")
          {
            auto xmin = values<double>(s["xmin"]), ymin = values<double>(s["ymin"]);
            auto xmax = values<double>(s["xmax"]), ymax = values<double>(s["ymax"]);
            for (size_t i = 0; i < count; ++i)
              if (xmin[i] >= xmax[i] || ymin[i] >= ymax[i]) throw std::invalid_argument("Reader query bounds must have positive width and height");
          }
          else nonnegative(s, "radius", true);
        };
        query({"xmin", "ymin", "xmax", "ymax"});
        query({"xcenter", "ycenter", "radius"});
        if (s.contains("xmin") && s.contains("xcenter")) throw std::invalid_argument("Reader cannot combine circular and rectangular queries");
        // The collection parses the area of interest, and a plan without inputs has no collection
        if (s.contains("aoi") && !s.at("aoi").get<std::string>().empty())
        {
          std::string error;
          std::unique_ptr<PolygonShape> aoi(PolygonShape::from_wkt(s.at("aoi").get<std::string>(), error));
          if (!aoi) throw std::invalid_argument("Invalid area of interest: " + error);
        }
      }
      if (s.contains("filter"))
        for (const auto& f : values<std::string>(s["filter"]))
        {
          std::unique_ptr<Condition> condition(FilterParser().parse(f));
        }
      for (const auto& key : {"metrics", "method"})
        if (s.contains(key) && (name == "rasterize" || key == std::string("metrics")))
          for (const auto& metric : values<std::string>(s[key]))
            if (metric.empty() || metric.back() == '_') throw std::invalid_argument("Metric name cannot be empty or end in an underscore");
    }
    catch (const std::exception& e) { report.add("error", "invalid_parameters", e.what(), index, name); }
  }
  if (readers != 1) report.add("error", "invalid_reader", "Pipeline must contain exactly one reader");
  return !report.errors;
}

std::vector<std::string> names(const AttributeSchema& schema)
{
  std::vector<std::string> out;
  for (const auto& a : schema.attributes) out.push_back(a.name);
  return out;
}

json describe_schema(const AttributeSchema& schema)
{
  json out = json::array();
  for (const auto& a : schema.attributes)
    out.push_back({{"name", a.name}, {"type", a.attributeTypeToString()}, {"scale", a.scale_factor}, {"offset", a.value_offset}});
  return out;
}

json describe_crs(const CRS& crs, bool with_wkt = true)
{
  if (!crs.is_valid()) return nullptr;
  json out = {{"epsg", crs.get_epsg()}, {"geographic", crs.is_geographic()}, {"linear_units", crs.get_linear_units()}};
  if (with_wkt) out["wkt"] = crs.get_wkt();
  return out;
}

struct Input
{
  std::string path;
  AttributeSchema schema;
  CRS crs;
  bool known;
  bool participates;
  bool heads; // the first main file of a processed chunk: the stages receive the header of this file
};

std::vector<std::string> requirements(const json& s, Report& report, int index)
{
  std::set<std::string> required;
  const std::string name = s.at("algoname");
  if (s.contains("filter")) for (const auto& f : values<std::string>(s["filter"]))
  {
    if (!f.empty() && f[0] == '-')
      report.add("deferred", "filter_attributes_unknown", "LASlib filter attribute requirements are not inspected", index, name);
    else
    {
      std::unique_ptr<Condition> condition(FilterParser().parse(f));
      if (condition) required.insert(condition->get_name());
    }
  }
  if (name == "edit_attribute") required.insert(s.at("attribute"));
  if (name.rfind("classify_with_", 0) == 0) required.insert("Classification");
  if (name == "local_maximum" || name == "triangulate" ||
      (name == "sampling_pixel" && s.value("method", "random") != "random"))
    required.insert(AttributeAccessor(s.value("use_attribute", "Z")).get_name());
  if ((name == "local_maximum" || name == "transform_with") && !s.value("store_in_attribute", "").empty())
    required.insert(s["store_in_attribute"]);
  const char* key = (name == "rasterize" && !s.contains("connect")) ? "method" : "metrics";
  if ((name == "rasterize" || name == "summarise" || name == "neighborhood_metrics") && s.contains(key))
    for (const auto& metric : values<std::string>(s[key]))
    {
      const size_t pos = metric.find('_');
      const std::string fun = pos == std::string::npos ? metric : metric.substr(pos + 1);
      if (fun != "count") required.insert(AttributeAccessor(map_attribute(pos == std::string::npos ? "Z" : metric.substr(0, pos))).get_name());
    }
  return {required.begin(), required.end()};
}

std::vector<Attribute> additions(const json& s)
{
  std::vector<Attribute> attrs;
  const std::string name = s.at("algoname");
  if (name == "add_attribute")
  {
    static const std::map<std::string, AttributeType> types = {{"uchar", UINT8}, {"char", INT8}, {"ushort", UINT16}, {"short", INT16}, {"uint", UINT32}, {"int", INT32}, {"uint64", UINT64}, {"int64", INT64}, {"float", FLOAT}, {"double", DOUBLE}};
    attrs.emplace_back(s.at("name"), types.at(s.at("data_type")), s.value("scale", 1.0), s.value("offset", 0.0), s.at("description"));
  }
  if (name == "add_rgb") attrs = PointCloud::rgb_attributes();
  if (name == "svd")
  {
    std::string features = s.value("features", "");
    if (features.find('*') != std::string::npos) features = "CEapslocein";
    if (features.find('C') != std::string::npos) for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j)
      attrs.emplace_back("coeff" + std::to_string(i) + std::to_string(j), FLOAT, 1, 0, "Principal component coefficient");
    if (features.find('E') != std::string::npos) for (int i = 1; i <= 3; ++i)
      attrs.emplace_back("lambda" + std::to_string(i), FLOAT, 1, 0, "Eigen value " + std::to_string(i));
    const std::map<char, std::pair<std::string, std::string>> fields = {
      {'a', {"anisotropy", "anisotropy"}}, {'p', {"planarity", "planarity"}}, {'s', {"sphericity", "sphericity"}},
      {'l', {"linearity", "linearity"}}, {'o', {"omnivariance", "omnivariance"}}, {'c', {"curvature", "curvature"}},
      {'e', {"eigensum", "sum of eigen values"}}, {'i', {"inclination", "angle with vertical (degree)"}}};
    for (const auto& field : fields) if (features.find(field.first) != std::string::npos)
      attrs.emplace_back(field.second.first, FLOAT, 1, 0, field.second.second);
    if (features.find('n') != std::string::npos) for (const std::string axis : {"X", "Y", "Z"})
      attrs.emplace_back("normal" + axis, FLOAT, 1, 0, std::string(1, std::tolower(axis[0])) + " component of normal vector");
  }
  return attrs;
}

void inspect_schema(const json& s, json& stage, std::vector<Input>& inputs, Report& report)
{
  int index = stage["index"];
  const std::string name = s.at("algoname");
  auto required = requirements(s, report, index);
  // What the stage declared itself (Stage::inspect), from the parameters it parsed
  if (stage.contains("required_attributes"))
    for (const auto& attribute : stage.at("required_attributes").get<std::vector<std::string>>())
      if (std::find(required.begin(), required.end(), attribute) == required.end()) required.push_back(attribute);
  const auto added = additions(s);
  std::set<std::string> removed;
  stage["required_attributes"] = required;
  stage["added_attributes"] = json::array();
  for (const auto& a : added) stage["added_attributes"].push_back(a.name);
  const bool raster_maxima = name == "local_maximum" && s.contains("connect");
  if (raster_maxima)
    for (const auto& attribute : required)
      if (attribute != "X" && attribute != "Y" && attribute != "Z" && attribute != "Flags")
        report.add("error", "missing_attribute", "Raster local maxima use a derived cloud containing only X, Y, Z and Flags; attribute '" + attribute + "' is unavailable", index, name, "", attribute);
  for (auto& input : inputs)
  {
    if (!input.participates || !input.known) continue;
    if (!raster_maxima) for (const auto& attribute : required)
      if (!input.schema.has_attribute(attribute))
        report.add("error", "missing_attribute", "Required attribute '" + attribute + "' is missing at this stage; execution may otherwise use a zero fallback or fail", index, name, input.path, attribute);
    if (name == "transform_with" && !s.value("store_in_attribute", "").empty())
    {
      const auto* attr = input.schema.find_attribute(s["store_in_attribute"]);
      if (attr && attr->type != INT32 && attr->type != DOUBLE)
        report.add("error", "invalid_attribute_type", "Transformation target must have type int or double", index, name, input.path, attr->name);
    }
    for (const auto& a : added)
    {
      const auto* old = input.schema.find_attribute(a.name);
      const std::string alias = map_attribute(a.name);
      if (name == "add_rgb" && old && *old != a)
      {
        // PointCloud::add_rgb() succeeds on a cloud that has colours: PointCloud::add_attributes()
        // stops at the first attribute that exists with another definition and keeps it
        report.add("warning", "attribute_exists", "add_rgb stops at the attribute '" + a.name + "' of the input, which is kept as it is", index, name, input.path, a.name);
        break;
      }
      if ((old && *old != a) || (name == "add_attribute" && alias != a.name && input.schema.has_attribute(alias)))
        report.add("error", "attribute_collision", "Cannot add conflicting attribute '" + a.name + "'", index, name, input.path, a.name);
      else if (!old) input.schema.add_attribute(a);
    }
    std::vector<std::string> to_remove;
    const bool removes = name == "remove_attribute" || name == "remove_attributes" || name == "keep_attributes";
    if (removes && s.contains("name")) to_remove = {s.at("name")};
    if (removes && s.contains("names")) to_remove = s.at("names").get<std::vector<std::string>>();
    if (name == "remove_rgb") to_remove = {"R", "G", "B"};
    if (removes && s.contains("keep"))
    {
      const auto keep = s.at("keep").get<std::vector<std::string>>();
      for (const auto& a : input.schema.attributes)
        if (a.name != "X" && a.name != "Y" && a.name != "Z" && a.name != "x" && a.name != "y" && a.name != "z" && a.name != "flags" && std::find(keep.begin(), keep.end(), a.name) == keep.end())
          to_remove.push_back(a.name);
    }
    auto before = names(input.schema);
    for (const auto& a : to_remove) input.schema.remove_attribute(a);
    for (const auto& a : before) if (!input.schema.has_attribute(a)) removed.insert(a);
  }
  stage["removed_attributes"] = removed;

  // A LAS writer is given a version and a point data format, or derives them from the attributes
  // that reach it. LASio::init() refuses the pairs the format does not allow: it is asked here for
  // the header of each chunk, which is the one of its first file
  if (stage.contains("las_format"))
  {
    std::vector<std::pair<const Input*, std::string>> refused;
    size_t headers = 0;
    for (const auto& input : inputs)
    {
      if (!input.heads) continue;
      ++headers;
      if (!input.known) continue;
      int version = stage["las_format"]["version"];
      int pdrf = stage["las_format"]["pdrf"];
      const std::string refusal = LASio::resolve_format(input.schema, version, pdrf);
      if (!refusal.empty()) refused.push_back({&input, refusal});
    }
    // A file per chunk is written from the header of its chunk. A single file is written from the
    // header that reaches the writer first and keeps its format for the others: which one comes
    // first is only known to the plan when all of them are refused
    const bool merged = s.value("output", "").find('*') == std::string::npos;
    if (!merged)
      for (const auto& r : refused) report.add("error", "invalid_las_format", r.second, index, name, r.first->path);
    else if (!refused.empty() && refused.size() == headers)
      report.add("error", "invalid_las_format", refused[0].second, index, name, refused[0].first->path);
    else if (!refused.empty())
      report.add("deferred", "las_format_order", "The file is written with the LAS version and point data format of the first chunk that reaches the writer. Whether they are accepted depends on that chunk: " + refused[0].second, index, name, refused[0].first->path);
    stage.erase("las_format");
  }

  if (name == "callback" || name == "aggregate")
  {
    report.add("deferred", "opaque_stage", "Injected code is not invoked; its requirements, schema effects and side effects cannot be validated", index, name);
    if (name == "callback" && !s.value("no_las_update", false)) for (auto& input : inputs) input.known = false;
  }
}

// `stage_crs` holds, for each stage, the CRS of the points once the stage ran, as the engine
// resolved it while parsing: set_crs and transform_crs are followed without being named here.
void inspect_crs(const json& stages, const std::vector<CRS>& stage_crs, std::vector<Input>& inputs, FileCollection* catalog, Report& report)
{
  CRS first;
  bool catalog_writer = false;
  for (const auto& stage : stages) catalog_writer |= stage.at("algoname") == "write_vpc";
  for (const auto& input : inputs)
  {
    if (!input.participates && !catalog_writer) continue;
    if (!input.crs.is_valid())
      report.add("warning", "missing_crs", "Input CRS is missing; coordinate compatibility cannot be established", 0, "", input.path);
    else if (!first.is_valid()) first = input.crs;
    else if (!(first == input.crs))
      report.add("warning", "mixed_crs", "Participating input files have different CRS: extents and queries are expressed in the CRS of the first file and each file is read in its own CRS; only transform_crs reprojects coordinates", 0, "", input.path);
  }
  CRS previous = catalog ? catalog->get_crs() : first;
  int index = 0;
  bool warned_units = false;
  for (const auto& s : stages)
  {
    const std::string name = s.at("algoname");
    if (name == "build_catalog") continue;
    const CRS& current = stage_crs.at(index);
    ++index;
    if (name == "set_crs" && !current.is_valid())
      report.add("error", "invalid_crs", "set_crs requires a recognized EPSG code or valid WKT", index, name);
    if (!(current == previous)) warned_units = false;
    previous = current;
    if (name == "write_vpc" && !inputs.empty() && !current.is_valid())
      report.add("error", "missing_output_crs", "Writing a VPC requires a valid CRS; assign one before write_vpc", index, name);
    if (name == "write_vpc" && catalog && catalog->get_format() == DATAFRAME)
      report.add("error", "unsupported_input", "Cannot write a VPC from a data.frame", index, name);
    if (name == "write_vpc" && catalog && catalog->get_format() == XPTR)
      report.add("error", "unsupported_input", "Cannot write a VPC from an in-memory point cloud: it has no file to list", index, name);
    if (name == "load_raster")
    {
      GDALdataset::initialize_gdal();
      std::unique_ptr<GDALDataset, void(*)(GDALDataset*)> raster(
        static_cast<GDALDataset*>(GDALOpenEx(s.at("file").get<std::string>().c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY, nullptr, nullptr, nullptr)),
        [](GDALDataset* p) { if (p) GDALClose(p); });
      if (raster)
      {
        CRS raster_crs(raster->GetProjectionRef());
        if (!raster_crs.is_valid()) report.add("warning", "missing_raster_crs", "Raster CRS is missing; alignment cannot be established", index, name);
        else if (current.is_valid() && !(current == raster_crs))
          report.add("error", "raster_crs_mismatch", "Raster CRS differs from the point-cloud CRS; load_raster does not reproject", index, name);
      }
    }
    const bool spatial = s.contains("res") || s.contains("ws") || s.contains("distance") || s.contains("r") ||
                         name == "triangulate" || name.rfind("classify_with_", 0) == 0;
    if (spatial && current.is_valid() && !warned_units)
    {
      if (current.is_geographic())
        report.add("warning", "geographic_crs", "Spatial distances, grid sizes and buffers operate in coordinate units; this CRS uses angular coordinates", index, name);
      else if (!current.is_meters())
        report.add("warning", "nonmetric_crs", "Spatial parameters use coordinate units; this CRS does not use metres", index, name);
      warned_units = true;
    }
  }
}

struct Destination { std::string path; int index; std::string stage; };

// The collections the parser adds a spatial index writer to: LAS files, alone or mixed with EPT
bool indexable(FileCollection* catalog)
{
  return catalog->get_format() == LASFILE || catalog->get_format() == MIXEDFILE;
}

void inspect_outputs(const json& stages, const json& processing, FileCollection* catalog,
                     const std::vector<Chunk>& chunks, bool chunks_known,
                     const std::vector<Input>& inputs, Report& report)
{
  // Every path, input or output, is resolved once. An output is then looked up among the inputs
  // and among the outputs recorded before it, instead of being compared with each of them.
  PathIndex<std::string> sources;
  auto source = [&sources](const std::string& path) { sources.add(resolve_path(path), path); };
  for (const auto& input : inputs) if (input.path != "data.frame" && input.path != "xptr") source(input.path);
  // Input rasters and catalog manifests must also survive execution.
  for (const auto& s : stages)
  {
    const std::string name = s.at("algoname");
    if (name == "load_raster") source(s.at("file"));
    if (name == "build_catalog" && s.contains("files"))
      for (const auto& f : values<std::string>(s["files"])) source(f);
  }
  PathIndex<Destination> destinations;
  auto record = [&](const std::string& path, int index, const std::string& stage, bool may_overwrite_input = false)
  {
    if (remote(path))
    {
      report.add("deferred", "remote_output", "Remote output identity and write access are not inspected", index, stage, path);
      return;
    }
    std::error_code ec;
    const ResolvedPath resolved = resolve_path(path);
    const bool exists = resolved.exists;
    if (!may_overwrite_input)
    {
      const std::string* input = sources.find(resolved);
      if (input) report.add("error", "output_overwrites_input", "Output would overwrite an input: " + path, index, stage, *input);
    }
    bool alias = false;
    const Destination* previous = destinations.find(resolved, &alias);
    if (previous && !alias)
      report.add("error", "output_collision", "Output collision at '" + path + "' with " + previous->stage + " (stage " + std::to_string(previous->index) + ")", index, stage);
    else if (previous)
      report.add("error", "output_collision", "Output collision through a filesystem alias: " + path, index, stage);
    destinations.add(resolved, Destination{path, index, stage});
    if (exists)
    {
      if (fs::is_directory(path, ec)) report.add("error", "output_is_directory", "Output path is a directory: " + path, index, stage);
      else report.add("warning", "output_exists", "Existing output may be overwritten during execution: " + path, index, stage);
    }
    fs::path parent = fs::absolute(path).parent_path();
    if (!fs::is_directory(parent, ec)) report.add("error", "output_parent_missing", "Output parent directory does not exist: " + parent.string(), index, stage);
  };
  auto add = [&](int index, const std::string& stage, const std::string& templ,
                 const std::string& mode, const std::vector<std::string>& paths, bool embedded = false)
  {
    report.data["outputs"].push_back({{"stage_index", index}, {"stage", stage}, {"template", templ}, {"mode", mode}, {"paths", paths}});
    for (const auto& path : paths) record(path, index, stage, embedded);
  };
  auto unique_paths = [](std::vector<std::string>& paths)
  {
    std::set<std::string> keys;
    paths.erase(std::remove_if(paths.begin(), paths.end(), [&](const std::string& path) {
      return !keys.insert(path_key(path)).second;
    }), paths.end());
  };
  int index = 0;
  bool explicit_lax = false;
  for (const auto& s : stages)
  {
    std::string name = s.at("algoname");
    if (name == "build_catalog") continue;
    ++index;
    const auto& detail = report.data["stages"].at(index - 1);
    const std::string output_type = detail.value("output_type", "");
    if (name == "write_lax")
    {
      explicit_lax = true;
      std::vector<std::string> paths;
      if (catalog && indexable(catalog))
      {
        const auto& headers = catalog->get_headers();
        const auto& files = catalog->get_files();
        for (size_t i = 0; i < files.size(); ++i)
        {
          if (headers[i].signature != "LASF") continue;
          if (s.value("embedded", false)) paths.push_back(files[i].string());
          else { fs::path p = files[i]; p.replace_extension(".lax"); paths.push_back(p.string()); }
        }
      }
      unique_paths(paths);
      add(index, name, "", s.value("embedded", false) ? "in_place_index" : "sidecar", paths, s.value("embedded", false));
      continue;
    }
    std::string output = s.value("output", "");
    if (output.empty())
    {
      if (name == "write_las" || name == "write_pcd" || name == "write_vpc")
        report.add("error", "missing_output", "Writer requires a nonempty output path", index, name);
      else if (!output_type.empty()) add(index, name, output, "in_memory", {});
      continue;
    }
    if (name == "write_las" && output.size() >= 9 && output.compare(output.size()-9, 9, ".copc.las") == 0)
      output.erase(output.size()-9, 5);
    if (name == "write_vpc" && fs::path(output).extension() != ".vpc")
      report.add("error", "invalid_output_format", "A virtual point cloud output must have the extension '.vpc'", index, name);
    if (std::count(output.begin(), output.end(), '*') > 1)
      report.add("error", "invalid_output_template", "Only one '*' placeholder is supported in an output path", index, name);
    if (!output_type.empty())
    {
      GDALdataset::initialize_gdal();
      const size_t dot = output.find_last_of('.');
      const std::string ext = dot == std::string::npos ? "" : output.substr(dot+1);
      const auto driver_name = GDALdataset::extension2driver.find(ext);
      GDALDriver* driver = driver_name == GDALdataset::extension2driver.end() ? nullptr : GetGDALDriverManager()->GetDriverByName(driver_name->second.c_str());
      const char* supports = driver ? driver->GetMetadataItem(output_type == "raster" ? GDAL_DCAP_RASTER : GDAL_DCAP_VECTOR) : nullptr;
      const char* creates = driver ? driver->GetMetadataItem(GDAL_DCAP_CREATE) : nullptr;
      if (!supports || std::string(supports) != "YES" || !creates || std::string(creates) != "YES")
        report.add("error", "invalid_output_format", "No supported " + output_type + " output driver for: " + output, index, name);
      else
      {
        static const std::set<std::string> modeled = {"GTiff", "GPKG", "GeoJSON", "FlatGeobuf", "SQLite", "netCDF", "KML", "GPX", "DXF", "XLSX", "ODS", "CSV", "ESRI Shapefile"};
        if (!modeled.count(driver_name->second))
          report.add("deferred", "output_sidecars_unknown", "Auxiliary outputs of this GDAL driver are not modeled; additional path collisions may exist", index, name);
      }
    }
    std::vector<std::string> paths;
    const bool wildcard = output.find('*') != std::string::npos && name != "write_vpc";
    if (!wildcard) paths.push_back(output);
    else if (chunks_known)
    {
      for (const auto& chunk : chunks)
      {
        if (!chunk.process || chunk.main_files.empty()) continue;
        std::string path = output;
        path.replace(path.find('*'), 1, chunk.name);
        paths.push_back(path);
      }
    }
    else report.add("deferred", "output_paths_unknown", "Per-chunk output paths need complete input bounds and chunk metadata", index, name);
    add(index, name, output, wildcard ? "per_chunk" : "merged", paths);
    if (output_type == "vector" && fs::path(output).extension() == ".shp")
    {
      std::vector<std::string> sidecars;
      for (const auto& path : paths) for (const auto& ext : {".shx", ".dbf", ".prj", ".cpg"})
      {
        fs::path sidecar = path;
        sidecar.replace_extension(ext);
        sidecars.push_back(sidecar.string());
      }
      add(index, name, output, "sidecar", sidecars);
    }
  }
  if (catalog && !explicit_lax && indexable(catalog) && !catalog->check_spatial_index())
  {
    std::vector<std::string> paths;
    const auto& headers = catalog->get_headers();
    const auto& files = catalog->get_files();
    for (size_t i = 0; i < files.size(); ++i) if (!headers[i].spatial_index && headers[i].signature == "LASF")
    {
      if (files.size() > 1 && chunks_known && !inputs[i].participates) continue;
      fs::path p = files[i]; p.replace_extension(".lax"); paths.push_back(p.string());
    }
    unique_paths(paths);
    if (!paths.empty()) add(0, "automatic_spatial_index", "", "sidecar", paths);
  }
  for (const auto& key : {"log_file", "profile_file", "progress_file"})
    if (!run_options::processing<std::string>(processing, key).empty()) add(0, key, processing.at(key), "merged", {processing.at(key)});
}

// The first two processed chunks whose extents overlap, {-1, -1} when none do. Extents that only
// share an edge do not overlap, and chunks in different CRS are not compared.
std::pair<int, int> overlapping_chunks(const std::vector<Chunk>& chunks)
{
  std::vector<int> order;
  for (size_t i = 0; i < chunks.size(); ++i)
    if (chunks[i].process && !chunks[i].main_files.empty()) order.push_back(static_cast<int>(i));
  std::sort(order.begin(), order.end(), [&chunks](int a, int b) { return chunks[a].xmin < chunks[b].xmin; });
  for (size_t a = 0; a < order.size(); ++a)
  {
    const Chunk& p = chunks[order[a]];
    for (size_t b = a + 1; b < order.size() && chunks[order[b]].xmin < p.xmax; ++b)
    {
      const Chunk& q = chunks[order[b]];
      if (q.ymin < p.ymax && p.ymin < q.ymax && p.crs == q.crs) return {std::min(order[a], order[b]), std::max(order[a], order[b])};
    }
  }
  return {-1, -1};
}

json make_plan(const json& config, Report& report)
{
  const json processing = config.value("processing", json::object());
  json stages = config.at("pipeline");
  if (stages.is_array()) for (const auto& stage : stages)
    if (stage.is_object() && stage.value("algoname", "") == "build_catalog") report.data["scope"] = "inputs";
  finite_numbers(processing);
  nonnegative(processing, "buffer"); nonnegative(processing, "chunk");
  for (const auto& option : processing.items())
  {
    if (processing_models().count(option.key())) continue;
    // An option of the run that is not used
    if (run_options::is_default(run_options::processing_defaults(), option.key(), option.value())) continue;
    report.add("deferred", "unmodeled_option", "Processing option '" + option.key() + "' is not modeled by the planner; its effect on execution is not assessed", 0, "", "", "", option.key());
  }
  const std::string strategy = run_options::processing<std::string>(processing, "strategy");
  const double requested_buffer = run_options::processing<double>(processing, "buffer");
  const double requested_chunk = run_options::processing<double>(processing, "chunk");
  std::vector<int> ncores;
  if (processing.contains("ncores"))
  {
    for (const auto& v : values<double>(processing["ncores"]))
    {
      // Pipeline stores an unused second zero for non-nested strategies.
      const bool inactive = strategy != "nested" && !ncores.empty() && v == 0;
      if ((!inactive && v < 1) || v > INT_MAX || std::floor(v) != v) throw std::invalid_argument("Active ncores values must be positive integers");
      ncores.push_back(static_cast<int>(v));
    }
  }
  if (ncores.empty()) ncores.push_back(static_cast<int>(std::ceil(omp_get_num_threads()/2.0)));
  if (strategy != "sequential" && strategy != "concurrent-points" && strategy != "concurrent-files" && strategy != "nested")
    throw std::invalid_argument("Unknown parallel strategy: " + strategy);
  if (strategy == "nested" && ncores.size() != 2) throw std::invalid_argument("Nested strategy requires two ncores values");
  report.data["processing"]["requested"] = {{"strategy", strategy}, {"ncores", ncores},
    {"buffer", requested_buffer}, {"chunk", requested_chunk},
    {"concurrent_files", (strategy == "concurrent-files" || strategy == "nested") ? ncores[0] : 1},
    {"concurrent_points", strategy == "nested" ? ncores[1] : strategy == "concurrent-points" ? ncores[0] : 1}};
  // A checkpointed run is another executor (execute_checkpoint()), with its own admission checks,
  // chunk sizing and saved state. The plan inspects the whole declared pipeline without reading
  // or changing that state, and never certifies those checks. Unset, the two options change
  // nothing. 'resume' without a checkpoint is refused by execute() itself.
  const std::string resume_refused = run_options::resume_refusal(processing);
  if (!resume_refused.empty())
    report.add("error", "invalid_configuration", resume_refused, 0, "", "", "", "resume");
  else if (!run_options::processing<std::string>(processing, "checkpoint").empty())
    report.add("deferred", "checkpoint_validation_deferred", "Checkpoint admission and saved resume state are checked by execution, not by this plan; listed chunks describe the full pipeline");
  if (!check_structure(stages, report)) return report.finish();

  // Remote readers may probe point payloads (notably EPT), so do not open them
  // while promising a metadata-only plan. Local manifests retain unknown schema.
  bool had_catalog = false;
  bool deferred_catalog = false;
  for (auto& s : stages)
  {
    if (s.at("algoname") != "build_catalog") continue;
    had_catalog = true;
    report.data["scope"] = "inputs";
    if (run_options::catalog<std::string>(s, "type") == "files")
      for (const auto& file : values<std::string>(s.at("files")))
        if (remote(file) || is_ept_endpoint(file)) deferred_catalog = true;
  }
  for (const auto& s : stages)
    if (s.at("algoname") == "load_raster" && remote(s.at("file")))
    {
      report.add("deferred", "remote_raster", "Remote raster metadata is not opened by planning; dependent stage checks remain incomplete");
      return report.finish();
    }
  // The parser is handed a catalog in every case: with its files when the plan opens them, and
  // without otherwise, for what it says of the run whatever the files are
  json parse_stages = stages;
  if (deferred_catalog)
  {
    for (const auto& file : values<std::string>(stages[0].at("files")))
      report.data["inputs"].push_back({{"path", file}, {"attributes", nullptr}, {"bounds", nullptr}, {"crs", nullptr}, {"points", nullptr}});
    parse_stages[0].erase("files");
    report.add("deferred", "remote_metadata", "Remote and EPT input metadata are not opened by planning; schemas, CRS, chunks and expanded outputs remain unchecked");
  }
  else if (!had_catalog)
  {
    parse_stages.insert(parse_stages.begin(), json::object({{"algoname", "build_catalog"}}));
    report.add("deferred", "missing_inputs", "No inputs supplied; input attributes, CRS, chunks and output expansion remain unchecked");
  }

  // Independent files: each file is a job read alone. The mode is resolved as execute() resolves
  // it, on the catalog, and the parser then refuses what execution refuses of it: a buffer or a
  // chunk size, an input that is not a file, a reader with queries or an area of interest,
  // keep_latest, and files that would write the same '*' output.
  if (!resolve_independent_files(processing, parse_stages[0])) throw std::invalid_argument(last_error);
  const bool independent = parse_stages[0].at("independent_files");
  report.data["processing"]["requested"]["independent_files"] = independent;

  // The parser asks PROJ for coordinate transformations as execution does: for transform_crs, and
  // to express the extents of a collection whose files are in several CRS. PROJ reads its own
  // database and grids; told to fetch the grids it misses, it would download them, which a plan
  // must not do. The code that builds a transformation refuses it to an inspection in that case
  // (PROJ_NETWORK_REFUSAL), wherever it is, and the pipeline is left uninspected.
  Engine engine;
  if (!engine.parse(parse_stages, false, true))
  {
    const bool limited = last_error.find("Inspection chunk limit") != std::string::npos;
    const bool unknown = last_error.find("Inspection metadata unavailable") != std::string::npos;
    if (last_error.find(PROJ_NETWORK_REFUSAL) != std::string::npos)
      report.add("deferred", "proj_network", "PROJ networking is enabled: planning does not build coordinate transformations that may download grids; the pipeline is not inspected");
    else
      report.add(limited || unknown ? "deferred" : "error", limited ? "plan_limit" : unknown ? "remote_metadata" : "invalid_configuration", last_error);
    return report.finish();
  }
  FileCollection* catalog = engine.get_catalog();
  const bool bounds_known = catalog && catalog->has_complete_bounds();

  // The parser tells the files that would write the same output from the chunks of the collection.
  // Of inputs the plan does not open it knows the paths: a remote file and an EPT endpoint are one
  // job each, named after their path, and execution fails if it cannot read one of them. A local
  // file given with them is not opened either, and read() leaves it out when it cannot read it or
  // it holds no point: a name it shares with another input is a refusal of execution only if both
  // are read, which the plan cannot tell
  if (independent && deferred_catalog)
  {
    const auto paths = values<std::string>(stages[0].at("files"));
    const std::vector<bool> noprocess = stages[0].contains("noprocess") ? stages[0].at("noprocess").get<std::vector<bool>>() : std::vector<bool>();
    std::vector<std::pair<std::string, std::string>> jobs, possible_jobs;
    for (size_t i = 0; i < paths.size(); ++i)
    {
      const bool processed = noprocess.size() != paths.size() || !noprocess[i];
      if (!processed) continue;
      possible_jobs.push_back({FileCollection::chunk_name(paths[i]), paths[i]});
      if (remote(paths[i]) || is_ept_endpoint(paths[i])) jobs.push_back(possible_jobs.back());
    }
    const std::string refusal = Engine::same_output_refusal(stages, jobs);
    if (!refusal.empty())
    {
      report.add("error", "invalid_configuration", refusal);
      return report.finish();
    }
    const std::string possible = Engine::same_output_refusal(stages, possible_jobs);
    if (!possible.empty())
      report.add("deferred", "independent_output_names", "Execution refuses the run if it reads both files; planning does not open a local file given with remote inputs or EPT endpoints: " + possible);
  }
  // A data.frame (or a lidR LAS) is read as one chunk: with a reader of several queries execution returns the
  // first query only, so several chunks are an error for it. An in-memory point cloud (lasrcloud) serves every
  // query of a reader, but from the same cloud, one query after the other: what a stage changed in the points
  // for a query is what the queries after it read (a second HAG attribute, a ground added twice), where a file
  // is read anew for each. Its plan is the one of a file when no stage changes the points, and is deferred
  // otherwise. A catalog that itself carries a chunk size, which the API never writes for an in-memory input, is
  // not supported: execution does not clip the cloud to such tiles. The chunks a query is split into on the
  // memory, below, are deferred on their own (memory_sized_chunks)
  if (catalog && catalog->get_number_chunks() > 1)
  {
    const bool cloud = catalog->get_format() == XPTR;
    if (catalog->get_format() == DATAFRAME || (cloud && run_options::catalog<double>(parse_stages[0], "chunk") > 0))
      report.add("error", "unsupported_chunking", "Multiple processing chunks for an in-memory input are not supported");
    else if (cloud && !engine.leaves_points_unchanged())
      report.add("deferred", "shared_in_memory_cloud", "The queries of an in-memory point cloud are read from the same cloud one after the other: a stage that changes the points changes them for the queries that follow, which planning does not model");
  }
  // The API gives the catalog of an in-memory input no chunk size, whatever was asked for
  const bool chunk_ignored = requested_chunk > 0 && run_options::ignores_chunk(run_options::catalog<std::string>(parse_stages[0], "type"));
  if (chunk_ignored)
    report.add("warning", "chunk_ignored", "The chunk size does not apply to an in-memory input and is ignored", 0, "", "", "", "chunk");

  // The loops as execute() sets them before it looks at the chunks
  int files = 1, points = 1;
  const int requested_cores = ncores[0];
  ncores[0] = std::min(ncores[0], available_threads());
  if (strategy == "concurrent-points") points = ncores[0];
  if (strategy == "concurrent-files") files = ncores[0];
  if (strategy == "nested") { files = ncores[0]; points = ncores[1]; }
  fold_parallelism_without_openmp(files, points);

  // Execution cuts a collection made of one EPT endpoint into octree cells read concurrently when
  // the gate of execute() lets it: no stage can tell the cells from the chunks asked for. The cells
  // come from the hierarchy of the endpoint, which planning does not read, so the chunks of such a
  // run cannot be described: planning never opens an EPT endpoint and lists no chunk for one
  if (deferred_catalog)
  {
    const auto paths = values<std::string>(stages[0].at("files"));
    const bool one_endpoint = paths.size() == 1 && is_ept_endpoint(paths[0]);
    if (one_endpoint && !FileCollection::keeps_ept_chunks(run_options::catalog<double>(parse_stages[0], "chunk"), independent) &&
        api_internal::should_auto_partition_ept(EPTFILE, engine.is_parallelizable(), engine.use_rcapi(), files, engine.is_chunk_agnostic()))
      report.add("deferred", "ept_partitioned_chunks", "Execution may read the EPT endpoint as octree cells cut from its chunks, read concurrently (LASR_EPT_PARTITIONS cells, " +
                 std::to_string(api_internal::default_ept_auto_partitions) + " by default): no stage of the pipeline depends on the chunks it is given. The cells come from the hierarchy of the endpoint, which planning does not read", 0, "", paths[0]);
  }

  std::vector<Chunk> chunks;
  std::set<std::string> participating;
  std::set<std::string> heading;
  if (bounds_known)
  {
    // execute() splits the rectangles of a query that do not fit in the memory a chunk may take.
    // The same split is applied here, from the same auto_chunk(), but it follows the memory
    // available now: when it changes the chunks, the plan cannot promise the chunks of a later
    // run. Independent files are never split: the collection leaves them as they are.
    const int queried = catalog->get_number_chunks();
    const AutoChunk sizing = auto_chunk(engine, files);
    if (sizing.sized && !catalog->set_auto_chunk(sizing.budget, sizing.bytes_per_point, sizing.bytes_per_area))
      throw std::runtime_error(last_error);
    if (catalog->get_number_chunks() != queried)
      report.add("deferred", "memory_sized_chunks", "Queries larger than the memory a chunk may take are split at execution from the memory then available; the listed chunks and per-chunk outputs follow the memory available now");

    report.data["chunks"] = json::array();
    for (int i = 0; i < catalog->get_number_chunks(); ++i)
    {
      Chunk chunk;
      if (!catalog->get_chunk(i, chunk)) throw std::runtime_error(last_error);
      if (chunk.process && !chunk.is_empty())
      {
        heading.insert(path_key(chunk.main_files[0]));
        for (const auto& f : chunk.main_files) participating.insert(path_key(f));
        for (const auto& f : chunk.neighbour_files) participating.insert(path_key(f));
      }
      // Bounds are in the CRS of the chunk: the one of its file, or of the collection for a query
      report.data["chunks"].push_back({{"index", i+1}, {"id", chunk.id}, {"name", chunk.name},
        {"process", chunk.process}, {"empty", chunk.is_empty()}, {"bounds", {chunk.xmin, chunk.ymin, chunk.xmax, chunk.ymax}},
        {"buffer", chunk.buffer}, {"main_files", chunk.main_files}, {"neighbor_files", chunk.neighbour_files},
        {"crs", describe_crs(chunk.crs, false)}, {"query", chunk.is_query},
        {"query_bounds", chunk.is_query ? json({chunk.qxmin, chunk.qymin, chunk.qxmax, chunk.qymax}) : json(nullptr)},
        {"aoi", chunk.aoi != nullptr}});
      chunks.push_back(chunk);
    }
  }
  else if (catalog) report.add("deferred", "unknown_bounds", "Complete input bounds are unavailable without reading points; chunks and per-chunk output paths remain unchecked");

  // A file the collection left out is not an input of the run: say so instead of losing it silently
  if (catalog) for (const auto& discarded : catalog->get_discarded_files())
    report.add("warning", "input_discarded", "Input is not part of the collection and will not be processed: " + discarded.reason, 0, "", discarded.path);

  // The PCD reader reads one file per chunk, whole: when execution opens a chunk, PCDio::query()
  // refuses several files, neighbours read for a buffer, and reader filters. It is asked here.
  if (catalog && catalog->get_format() == PCDFILE)
  {
    int index = 0;
    for (const auto& s : stages)
    {
      const std::string name = s.at("algoname");
      if (name == "build_catalog") continue;
      ++index;
      if (name != "reader" && name != "reader_las") continue;

      // The filters as Engine::parse() hands them to the reader
      const std::vector<std::string> filters = s.contains("filter") ? values<std::string>(s.at("filter")) : std::vector<std::string>{""};
      const std::string refused = PCDio::query_refusal(1, 0, filters);
      if (!refused.empty()) report.add("error", "pcd_reader_filter", refused, index, name);

      bool several = false, buffered = false;
      for (auto& chunk : chunks)
      {
        if (!chunk.process || chunk.is_empty()) continue;
        const std::string refusal = PCDio::query_refusal(chunk.main_files.size(), chunk.neighbour_files.size(), {});
        if (refusal.empty()) continue;
        bool& reported = chunk.main_files.size() > 1 ? several : buffered;
        if (!reported)
          report.add("error", chunk.main_files.size() > 1 ? "pcd_reader_multiple_files" : "pcd_reader_buffer",
                     refusal + " (chunk '" + chunk.name + "')", index, name, chunk.main_files[0]);
        reported = true;
      }
    }
  }

  std::vector<Input> inputs;
  if (catalog)
  {
    const auto& headers = catalog->get_headers();
    const auto& files = catalog->get_files();
    for (size_t i = 0; i < headers.size(); ++i)
    {
      const auto& h = headers[i];
      const std::string file = files[i].string();
      bool participates = !bounds_known || participating.count(path_key(file));
      bool heads = !bounds_known || heading.count(path_key(file));
      CRS crs = h.signature == "data.frame" ? catalog->get_crs() : h.crs;
      inputs.push_back({file, h.schema, crs, !h.schema.attributes.empty(), participates, heads});
      json bounds = nullptr;
      if (std::isfinite(h.min_x) && std::isfinite(h.max_x) && std::isfinite(h.min_y) && std::isfinite(h.max_y) && h.min_x <= h.max_x && h.min_y <= h.max_y)
        bounds = {h.min_x, h.min_y, h.max_x, h.max_y};
      report.data["inputs"].push_back({{"path", file}, {"format", h.signature}, {"points", h.number_of_point_records},
        {"attributes", h.schema.attributes.empty() ? json(nullptr) : describe_schema(h.schema)}, {"crs", describe_crs(crs)},
        {"bounds", bounds}, {"participates", participates}, {"spatial_index", h.spatial_index}});
      if (participates && h.schema.attributes.empty())
        report.add("deferred", "unknown_schema", "Input attribute schema is unavailable in inspected metadata", 0, "", file);
    }
    // Different schemas are allowed by the reader, but can lose fields/types
    // when a chunk merges multiple files under the first file's layout. The
    // coordinates are not concerned: tiles usually have their own offset, and
    // the readers requantize the coordinates of the files they merge.
    auto layout = [](const AttributeSchema& schema)
    {
      json attributes = describe_schema(schema);
      for (auto& a : attributes)
        if (a.at("name") == "X" || a.at("name") == "Y" || a.at("name") == "Z") { a.erase("scale"); a.erase("offset"); }
      return attributes;
    };
    const Input* reference = nullptr;
    for (const auto& input : inputs) if (input.participates && input.known)
    {
      if (!reference) reference = &input;
      else if (layout(reference->schema) != layout(input.schema))
        report.add("warning", "schema_variation", "Participating input schemas differ; merged readers may use the first input's attribute layout", 0, "", input.path);
    }
  }
  json capabilities = engine.inspection_stages();
  std::map<std::string, json> by_uid;
  for (const auto& stage : capabilities) by_uid[stage.at("uid")] = stage;
  std::map<std::string, int> indices;
  std::vector<CRS> stage_crs;
  int index = 0;
  bool seen_reader = false;
  for (const auto& s : stages)
  {
    const std::string name = s.at("algoname");
    if (name == "build_catalog") continue;
    const std::string uid = s.at("uid");
    json detail = by_uid.at(uid);
    detail.erase("uid");
    detail["index"] = ++index;
    detail["name"] = name;
    detail.update(model_gaps(s));
    // What the stage itself will refuse when it runs (Stage::inspect)
    if (detail.contains("diagnostics"))
      for (const auto& d : detail.at("diagnostics"))
        report.add(d.at("severity"), d.at("code"), d.at("message"), index, name);
    detail.erase("diagnostics");
    stage_crs.push_back(CRS(detail.value("crs_wkt", "")));
    detail.erase("crs_wkt");
    detail["crs"] = describe_crs(stage_crs.back(), false);
    if ((name == "region_growing" || name == "random_walker") && s.contains("connect1") && s.contains("connect2"))
    {
      // One connection brings the surface and the other the tree tops, whatever stages they are
      const json& a = by_uid.at(s.at("connect1"));
      const json& b = by_uid.at(s.at("connect2"));
      auto raster = [](const json& stage) { return stage.value("output_type", "") == "raster"; };
      auto maxima = [](const json& stage) { return stage.value("maxima", false); };
      if (!((raster(a) && maxima(b)) || (raster(b) && maxima(a))))
        report.add("error", "invalid_connection", name + " requires one raster stage and one tree top stage", index, name);
    }
    if (name == "reader" || name == "reader_las") seen_reader = true;
    if ((name == "reader" || name == "reader_las") && catalog && catalog->get_aoi())
    {
      // The area of interest clips every chunk and rules out those it does not reach
      const PolygonShape* aoi = catalog->get_aoi();
      detail["aoi_bounds"] = {aoi->xmin(), aoi->ymin(), aoi->xmax(), aoi->ymax()};
    }
    if (!seen_reader && detail.value("read_points", false))
      report.add("error", "invalid_reader_order", "A stage that reads points must follow the reader", index, name);
    detail["dependencies"] = json::array();
    for (const auto& key : {"connect", "connect1", "connect2"}) if (s.contains(key)) detail["dependencies"].push_back(indices.at(s.at(key)));
    indices[uid] = index;
    inspect_schema(s, detail, inputs, report);
    report.data["stages"].push_back(detail);
    if (name == "write_pcd" && std::max(requested_buffer, engine.need_buffer()) > 0)
      report.add("error", "pcd_buffer", "PCD output does not support a buffered pipeline; effective buffer is " + std::to_string(std::max(requested_buffer, engine.need_buffer())), index, name);
    if ((name == "svd" || name == "neighborhood_metrics" || name == "classify_with_sor") && s.value("r", 0.0) == 0)
      report.add("warning", "data_dependent_neighborhood", "A finite buffer cannot guarantee complete k-nearest neighborhoods without inspecting point density", index, name);
  }
  report.data["capabilities"] = {{"streamable", engine.is_streamable()}, {"read_points", engine.need_points()},
    {"parallelizable", engine.is_parallelizable()}, {"parallelized", engine.is_parallelized()}, {"use_rcapi", engine.use_rcapi()}, {"required_buffer", engine.need_buffer()},
    {"memory_per_point", engine.memory_per_point()}, {"memory_per_area", engine.memory_per_area()}};
  if (bounds_known) adjust_parallelism(files, points, chunks.size(), engine.is_parallelized(), engine.is_parallelizable(), engine.use_rcapi());
  const double effective_buffer = std::max(requested_buffer, engine.need_buffer());
  report.data["processing"]["effective"] = {{"strategy", strategy}, {"ncores", ncores}, {"buffer", effective_buffer},
    {"chunk", chunk_ignored ? 0.0 : requested_chunk}, {"independent_files", independent}, {"concurrent_files", bounds_known ? json(files) : json(nullptr)},
    {"concurrent_points", bounds_known ? json(points) : json(nullptr)}};
  if (requested_cores > ncores[0]) report.add("warning", "cores_limited", "Requested cores exceed available threads and are clamped during execution");
  if (effective_buffer > requested_buffer)
    report.add("warning", "buffer_adjusted", "Requested buffer is raised to the stage minimum of " + std::to_string(effective_buffer));
  if (independent)
  {
    // The engine reads no buffer (Engine::need_buffer()), whatever the stages ask for
    if (engine.stages_buffer() > 0)
      report.add("warning", "buffer_disabled", "Independent files are read without the buffer of " + std::to_string(engine.stages_buffer()) + " the stages ask for; results may show edge effects at file boundaries");

    // Each job writes its own extent in a raster that is not written per file: where two files
    // overlap, the job written last replaces the other
    const std::pair<int, int> overlap = bounds_known ? overlapping_chunks(chunks) : std::pair<int, int>{-1, -1};
    int stage_index = 0;
    if (overlap.first >= 0) for (const auto& s : stages)
    {
      if (s.at("algoname") == "build_catalog") continue;
      const auto& detail = report.data["stages"].at(stage_index++);
      if (detail.value("output_type", "") != "raster" || s.value("output", "").find('*') != std::string::npos) continue;
      report.add("warning", "independent_overlap", "Independent files overlap ('" + chunks[overlap.first].main_files[0] + "' and '" + chunks[overlap.second].main_files[0] +
                 "'): each job writes its own extent in this raster and the job written last replaces the others there; use an output path with '*' for one raster per file",
                 stage_index, s.at("algoname"), chunks[overlap.second].main_files[0]);
    }
  }
  inspect_crs(stages, stage_crs, inputs, catalog, report);
  inspect_outputs(stages, processing, catalog, chunks, bounds_known, inputs, report);
  report.data["limitations"] = {"Plans inspect metadata and stage declarations, not point values, filtered counts or algorithm success.",
    "Output paths describe possible writes; empty chunks, filters and stop conditions can suppress outputs.",
    "Filesystem permissions, available disk space and external changes after planning are not guaranteed."};
  return report.finish();
}
} // namespace

std::vector<std::string> registered_stages()
{
  return Engine::stage_names();
}

nlohmann::json pipeline_plan(const nlohmann::json& config)
{
  Report report;
  try { return make_plan(config, report); }
  catch (const std::exception& e) { report.add("error", "invalid_configuration", e.what()); }
  catch (const std::string& e) { report.add("error", "invalid_configuration", e); }
  catch (const char* e) { report.add("error", "invalid_configuration", e); }
  return report.finish();
}
} // namespace api
