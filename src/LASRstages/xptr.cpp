#ifdef USING_R

#include "xptr.h"

#include <Rinternals.h>
#include <R.h>

// Finalizer function for the external pointer
extern "C" void las_finalizer(SEXP extPtr)
{
  PointCloud* las = static_cast<PointCloud*>(R_ExternalPtrAddr(extPtr));
  if (las)
  {
    delete las; // Free the memory
    R_ClearExternalPtr(extPtr); // Clear the external pointer
  }
}

// The point cloud is already in memory and is handed over as it is: nothing is read and nothing is
// clipped. Its points are flagged like the other readers flag theirs, against the chunk and the area
// of interest of this run. The flag is all the next stages have once the points are moved
// (transform_crs), and the one an earlier run left on this cloud must not outlive that run.
bool LASRreaderxptr::process(PointCloud*& las)
{
  las = this->las;

  while (las->read_point(true))
  {
    Point& p = las->point;
    p.set_buffered(p.inside_buffer(xmin, ymin, xmax, ymax, circular) || !aoi_contains(p.get_x(), p.get_y()));
  }

  return true;
}

bool LASRxptr::process(PointCloud*& las)
{
  this->las = las;
  return true;
};

SEXP LASRxptr::to_R()
{
  SEXP extPtr = R_MakeExternalPtr(las, R_NilValue, R_NilValue);
  R_RegisterCFinalizer(extPtr, las_finalizer);
  return extPtr;
};

void LASRxptr::merge(const Stage* other)
{
  const LASRxptr* o = dynamic_cast<const LASRxptr*>(other);
  las = o->las;
}

#endif
