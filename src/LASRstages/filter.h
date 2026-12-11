#ifndef LASRFILTER_H
#define LASRFILTER_H

#include "Stage.h"

class LASRfilter : public Stage
{
public:
  bool process(Point*& p) override;
  bool process(PointCloud*& las) override;
  bool is_streamable() const override { return true; };
  bool is_chunk_agnostic() const override { return true; }; // point by point
  std::string get_name() const override { return "filter"; };

  // multi-threading
  LASRfilter* clone() const override { return new LASRfilter(*this); };
};

class LASRfiltergrid : public Stage
{
public:
  bool process(PointCloud*& las) override;
  double need_buffer() const override { return res; };
  // Not chunk agnostic. The cells are those of a grid aligned on the resolution, but built on the
  // extent of the points of the chunk: a point on its lowest line has no cell below and joins the
  // one above (Grid::cell_from_xy), so the cell of such a point depends on where the chunk ends
  bool set_parameters(const nlohmann::json&) override;
  std::string get_name() const override { return "grid filter"; };

  // multi-threading
  LASRfiltergrid* clone() const override { return new LASRfiltergrid(*this); };

private:
  enum operators {MIN, MAX};
  double res;
  int op;
};

#endif