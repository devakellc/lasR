#ifndef IPF_H
#define IPF_H

#include "Stage.h"

class LASRipf: public Stage
{
public:
  LASRipf() = default;
  bool process(PointCloud*& las) override;
  double need_buffer() const override { return radius; };
  // The neighbours of a point are within the buffer. A point of the buffer itself is counted
  // against fewer neighbours than it has: the stages after this one must not read that far, which
  // is for the engine to check (Engine::chained_buffer())
  bool is_chunk_agnostic() const override { return true; };
  bool set_parameters(const nlohmann::json&) override;
  std::string get_name() const override { return "ipf"; };

  // multi-threading
  LASRipf* clone() const override { return new LASRipf(*this); };

private:
  double radius;
  int n;
  int classification;
};

#endif