#ifndef EPT_PARTITION_GATE_H
#define EPT_PARTITION_GATE_H

#include "FileCollection.h"

namespace api_internal {

// Default EPT auto-partition target when LASR_EPT_PARTITIONS is unset.
// Fixed at 32 (not 4×worker count): benchmarks on USGS 3DEP AOIs showed
// 4×16→64 partitions creates too many small chunks (~100) and loses to
// 8 workers at ~36 chunks; capping the target at 32 keeps chunk count stable
// while concurrent_files(16) still wins on large AOIs.
constexpr int default_ept_auto_partitions = 32;

// Predicate matching the gate in execute.cpp's auto-partition hook.
// Returns true iff the engine should call FileCollection::partition_ept
// before reading the chunk count.
//
// The cells are chunks nobody asked for, so the endpoint is partitioned only
// when no stage of the pipeline can tell (Engine::is_chunk_agnostic, from
// Stage::is_chunk_agnostic): what a run returns and writes must not depend on
// the parallel strategy. A stage that reports one result per chunk (a file
// named from a path templated with '*', a row of metrics, a hull, the value
// of a callback) keeps the chunks of the user, and so does a stage that has
// not been checked.
inline bool should_auto_partition_ept(PathType format,
                                      bool is_parallelizable,
                                      bool use_rcapi,
                                      int ncpu_outer_loop,
                                      bool chunk_agnostic)
{
  return is_parallelizable
      && !use_rcapi
      && chunk_agnostic
      && ncpu_outer_loop > 1
      && format == EPTFILE;
}

}  // namespace api_internal

#endif
