#ifndef LASRKEEPLATEST_H
#define LASRKEEPLATEST_H

#include "Stage.h"

class LASRkeeplatest : public Stage
{
public:
  bool process(PointCloud*& las) override;
  double need_buffer() const override { return res; };
  // The cells are those of a grid aligned on the resolution, whatever the chunk, and the buffer
  // completes a cell astride a chunk edge
  bool is_chunk_agnostic() const override { return true; };
  bool set_parameters(const nlohmann::json&) override;
  std::string get_name() const override { return "keep_latest"; };

  // multi-threading
  LASRkeeplatest* clone() const override { return new LASRkeeplatest(*this); };

private:
  double res;
  double window;
  std::string attribute;
};

#endif
