#ifndef LASRREADEPT_H
#define LASRREADEPT_H

#include "multireader.h"
#include "EPTio.h"

#include <memory>
#include <string>
#include <unordered_map>

class LASReptreader: public LASRmultireader
{
public:
  std::string get_name() const override { return "reader_ept"; }

  // multi-threading
  LASReptreader* clone() const override { return new LASReptreader(*this); };

  // The metadata index of each endpoint, shared with the collection (FileCollection::get_ept_indexes).
  // partition_ept walks the hierarchy into it after the pipeline is parsed, so the readers of the
  // chunks find the tiles there instead of reading the hierarchy pages again
  void set_ept_indexes(const std::unordered_map<std::string, std::shared_ptr<EPTio::HierarchyIndex>>& indexes);

protected:
  bool build_sources(Chunk& chunk) override;

private:
  std::unordered_map<std::string, std::shared_ptr<EPTio>> ept_cache;
  std::unordered_map<std::string, std::shared_ptr<const EPTio::HierarchyIndex>> ept_indexes;
};

#endif
