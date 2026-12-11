#ifndef LASR_PARALLELISM_H
#define LASR_PARALLELISM_H

#include <algorithm>

// Shared by execution and its read-only plan, applied to the loops the strategy asks for before
// anything else. Without OpenMP no two files are processed at once, but the LAS reader still
// decodes LAZ with std::thread (LAZblocks): the threads of the outer loop go to the inner one.
inline void fold_parallelism_without_openmp(int& files, int& points)
{
#ifndef _OPENMP
  if (files > 1)
  {
    if (files > points) points = files;
    files = 1;
  }
#else
  (void)files;
  (void)points;
#endif
}

// Shared by execution and its read-only plan. Preserve the executor's ordering:
// a single chunk swaps the loops before stage constraints are applied.
inline int adjust_parallelism(int& files, int& points, int chunks,
                               bool parallelized, bool parallelizable,
                               bool use_rcapi)
{
  if (chunks == 1 && files > 1) std::swap(files, points);
  if (files > chunks) files = chunks;
  if (!parallelized && points > 1) points = 1;
  int reason = 0;
  if ((!parallelizable || use_rcapi) && files > 1)
  {
    reason = !parallelizable ? 1 : 2;
    points = files;
    files = 1;
  }
  return reason;
}

#endif
