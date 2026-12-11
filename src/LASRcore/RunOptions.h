#ifndef LASR_RUNOPTIONS_H
#define LASR_RUNOPTIONS_H

#include <string>

#include "nlohmann/json.hpp"

// The options of a run that have a default, each with the value it takes when the configuration
// leaves it out. execute() reads the processing options and Engine::parse() the options of the
// catalog through processing() and catalog(), so the value declared here is the default that
// applies: there is no other copy of it.
//
// The read-only plan relies on that. The R and Python API write every option in the configuration
// whether it is used or not, so the plan cannot take the presence of an option it has no model for
// as a sign that the run differs from what it describes. At the value declared here the option
// changes nothing and the plan ignores it; at any other value the plan says it cannot assess it.
// An option that is read with a default of its own, away from these tables, is unknown to the plan
// at any value.
namespace run_options
{

inline const nlohmann::json& processing_defaults()
{
  static const nlohmann::json defaults = {
    {"strategy", "concurrent-points"},
    {"progress", true},
    {"verbose", false},
    {"buffer", 0.0},
    {"chunk", 0.0},
    {"independent_files", false},
    {"files", nullptr},  // the inputs of a configuration that has no catalog
    {"progress_file", ""},
    {"log_file", ""},
    {"profile_file", ""}
  };
  return defaults;
}

inline const nlohmann::json& catalog_defaults()
{
  static const nlohmann::json defaults = {
    {"type", "files"},
    {"buffer", 0.0},
    {"chunk", 0.0},
    {"independent_files", false}
  };
  return defaults;
}

// The value of a processing option: the one given, or its default
template <typename T>
T processing(const nlohmann::json& options, const char* key)
{
  return options.value(key, processing_defaults().at(key).get<T>());
}

// The value of an option of the catalog (the build_catalog stage): the one given, or its default
template <typename T>
T catalog(const nlohmann::json& options, const char* key)
{
  return options.value(key, catalog_defaults().at(key).get<T>());
}

// True for an option given at the value it takes when it is left out
inline bool is_default(const nlohmann::json& defaults, const std::string& key, const nlohmann::json& value)
{
  const auto option = defaults.find(key);
  return option != defaults.end() && *option == value;
}

}

#endif
