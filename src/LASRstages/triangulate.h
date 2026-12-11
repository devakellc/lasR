#ifndef LASRTRIANGULATE_H
#define LASRTRIANGULATE_H

#include "Stage.h"

#include <cstddef>
#include "Vector.h"
#include "Shape.h"

#include <unordered_set>

class Raster;

namespace delaunator
{
  class Delaunator;
}

class LASRtriangulate : public StageVector
{
public:
  LASRtriangulate();
  bool process(PointCloud*& las) override;
  bool interpolate(std::vector<double>& res, PointCloud* las, const Raster* raster = nullptr);
  bool contour(std::vector<Edge>& edges) const;

  // The mesh keeps the coordinates it was built from and does not follow a reprojection of the
  // point cloud. For the stages that connect to it: false, with last_error set, if transform_crs()
  // sits between this stage and 'consumer' in the pipeline
  bool usable_by(const Stage* consumer, const std::list<std::unique_ptr<Stage>>& pipeline) const;

  double need_buffer() const override { return 20.0; }
  bool leaves_points_unchanged() const override { return true; };

  // Per point: the coordinates delaunator triangulates, the vertex and the value the mesh keeps
  // of it, the delaunator arrays, and the second index that interpolating at the points builds
  // alongside. Its buckets follow the cell count and are not counted
  double memory_per_point() const override { return 2*sizeof(double) + sizeof(PointXYZ) + sizeof(double) + 15*sizeof(std::size_t) + sizeof(PointXYI) + sizeof(int); }
  void clear(bool last) override;
  bool write() override;
  bool set_parameters(const nlohmann::json&) override;
  std::string get_name() const override { return "triangulate"; }

  // multi-threading
  bool is_parallelizable() const override { return true; };
  LASRtriangulate* clone() const override { return new LASRtriangulate(*this); };

private:
  bool keep_large;
  double trim;
  std::vector<double> coords;
  std::vector<PointXYZ> vertices;
  std::vector<double> values;
  std::string use_attribute;
  delaunator::Delaunator* d;
};

#endif
