#include "readept.h"

#include "EPTio.h"

void LASReptreader::set_ept_indexes(const std::unordered_map<std::string, std::shared_ptr<EPTio::HierarchyIndex>>& indexes)
{
  ept_indexes.clear();
  for (const auto& kv : indexes) ept_indexes[kv.first] = kv.second;
}

bool LASReptreader::build_sources(Chunk& chunk)
{
  for (size_t i = 0 ; i < chunk.main_files.size() ; i++)
  {
    const std::string& file = chunk.main_files[i];

    // Keyed by position too: the same endpoint can be listed twice in a chunk
    std::shared_ptr<EPTio>& eptio = ept_cache[std::to_string(i) + ":" + file];
    if (!eptio) eptio = std::shared_ptr<EPTio>(new EPTio());
    eptio->set_aoi(chunk.aoi);

    auto index = ept_indexes.find(file);
    if (index != ept_indexes.end()) eptio->set_index(index->second);

    double qxmin, qymin, qxmax, qymax;
    chunk.query_bounds(qxmin, qymin, qxmax, qymax);

    eptio->query(file, qxmin, qymin, qxmax, qymax,
                 chunk.buffer, chunk.shape == ShapeType::CIRCLE, filters);
    sources.emplace_back(file, eptio);
  }

  return true;
}
