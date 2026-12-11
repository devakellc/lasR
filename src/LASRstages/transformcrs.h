#ifndef LASRTRANSFORMCRS_H
#define LASRTRANSFORMCRS_H

#include "Stage.h"
#include "CRS.h"

#include <memory>
#include <vector>

class OGRCoordinateTransformation;

// Reprojects the point cloud from its current CRS into a user-given target CRS
class LASRtransformcrs : public Stage
{
public:
  LASRtransformcrs();
  LASRtransformcrs(const LASRtransformcrs& other);
  // The copy ctor clones the transformations built on the main thread; forbid the shallow-copying default
  LASRtransformcrs& operator=(const LASRtransformcrs&) = delete;
  ~LASRtransformcrs();

  bool set_parameters(const nlohmann::json&) override;
  bool process(PointCloud*& las) override;
  void set_crs(const CRS& crs) override;
  bool set_chunk(Chunk& chunk) override;
  void get_extent(double& xmin, double& ymin, double& xmax, double& ymax) override;
  double translate_buffer_to_input(double downstream_buffer) const override;
  void inspect(nlohmann::json& entry) const override;

  std::string get_name() const override { return "transform_crs"; }

  // multi-threading: each clone owns its own copies of the (non thread-safe) transformations
  LASRtransformcrs* clone() const override { return new LASRtransformcrs(*this); }

private:
  struct Deleter { void operator()(OGRCoordinateTransformation* t) const; };
  using Transformation = std::unique_ptr<OGRCoordinateTransformation, Deleter>;
  struct Source { CRS crs; Transformation transform; }; // transform is null if it cannot be built

  bool build_transform();
  bool resolve_vertical();
  Transformation create_transform(const CRS& source) const;

private:
  CRS source_crs;
  CRS target_crs;
  bool transform_z;
  // One transformation per CRS the points may come in, built on the main thread when the pipeline is
  // parsed: the source CRS of the pipeline and, if the files are in different CRS, the CRS of the
  // other files. A CRS met only while processing is built then, by the thread that meets it.
  std::vector<Source> sources;
  OGRCoordinateTransformation* transform; // the one of the current chunk, owned by sources
  double target_to_source_buffer_scale;
  bool target_to_source_buffer_scale_valid;
};

#endif
