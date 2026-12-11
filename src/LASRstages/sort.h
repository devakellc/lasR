#ifndef LASRSORT_H
#define LASRSORT_H

#include "Stage.h"
#include "Interval.h"

class LASRsort : public Stage
{
public:
  LASRsort() : spatial(false) { };
  bool process(PointCloud*& las) override;
  bool set_parameters(const nlohmann::json&) override;

  // The grid, its ordered copy, the order, and the visited bits of the permutation
  double memory_per_point() const override { return spatial ? 2*sizeof(Interval) + sizeof(int) + 1 : 0; };
  std::string get_name() const override { return "sort"; };
  // Not chunk agnostic. It reports nothing, but the order it leaves is the one of the cells of a
  // grid built on the extent of the chunk (see LASRfiltergrid), and the stages after it that sum
  // floats add the points of a pixel in that order

  // multi-threading
  LASRsort* clone() const override { return new LASRsort(*this); };

private:
  bool spatial;
};

#endif