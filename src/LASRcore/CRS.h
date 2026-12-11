#ifndef CRS_H
#define CRS_H

#include "error.h"
#include <string>
#include <gdal_priv.h>

class CRS
{
public:
  CRS();
  CRS(int, bool warn = false);
  CRS(const std::string&, bool warn = false);
  OGRSpatialReference get_crs() const;
  int get_epsg() const;
  bool is_valid() const;
  double get_linear_units() const;
  bool is_meters() const;
  bool is_feets() const;
  bool is_geographic() const;
  bool is_compound() const;
  bool has_vertical() const;
  int get_vertical_epsg() const;
  void dump() const;
  bool operator==(const CRS& other) const;
  std::string get_wkt() const;

private:
  int epsg;
  bool valid;
  std::string wkt;
  OGRSpatialReference oSRS;
};

// Reproject an axis-aligned bounding box from `source` to `target` CRS. The boundary is
// densified before transforming so a curved (non-affine) reprojection is bounded correctly
// rather than only at the four corners. Returns false if the CRS are invalid, the
// transformation cannot be built, or no sample reprojects (the box is entirely outside the
// transform domain). An empty/unset box (min > max) is left unchanged and returns true.
// Builds and destroys its own transformation; a caller reprojecting many boxes between the
// same pair of CRS should keep one and call the other overload instead.
bool reproject_bbox(const CRS& source, const CRS& target, double& xmin, double& ymin, double& xmax, double& ymax);
bool reproject_bbox(OGRCoordinateTransformation* ct, double& xmin, double& ymin, double& xmax, double& ymax);

// True when PROJ may fetch the grids it misses from the network, which it then caches on disk.
// Also true when this cannot be told (GDAL < 3.4).
bool proj_network_enabled();

// A read-only inspection (the plan of a pipeline) downloads nothing. Wherever parsing a pipeline
// builds a coordinate transformation, an inspection first asks proj_network_enabled() and fails
// with this message instead: the extents of a collection in several CRS (FileCollection::read())
// and the transformations of transform_crs. The plan reports it as deferred. Code that builds a
// transformation while a pipeline is parsed must do the same.
extern const char* const PROJ_NETWORK_REFUSAL;

// Assemble a compound CRS. Returns an invalid CRS if an input is invalid or already compound.
CRS make_compound(const CRS& horizontal, const CRS& vertical);

#endif
