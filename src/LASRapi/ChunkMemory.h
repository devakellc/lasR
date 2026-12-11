#ifndef LASR_CHUNKMEMORY_H
#define LASR_CHUNKMEMORY_H

#include "api.h"
#include "Engine.h"
#include "FileCollection.h"
#include "macros.h"

// The share of the memory the chunks may take. The rest covers what no stage can declare: the
// allocator, the GDAL caches, the interpreter
#define AUTO_CHUNK_SHARE 0.7

namespace api
{

// What FileCollection::set_auto_chunk() sizes the chunks of a query on
struct ChunkMemory
{
  bool known;              // false: the chunks are not sized on the memory
  const char* unsized;     // why they are not, as execution logs it. Null when they are
  unsigned long long ram;  // bytes available, 0 if unknown
  double budget;           // bytes a chunk may take
  double bytes_per_point;  // bytes the pipeline holds per point read
  double bytes_per_area;   // bytes the pipeline holds per m2 covered
};

// Shared by execution and its read-only plan. The chunks held at once are the concurrent files, as
// requested and before adjust_parallelism() is applied. A concurrent-points run holds one.
inline ChunkMemory chunk_memory(const Engine& pipeline, const FileCollection& catalog, int concurrent_files)
{
  ChunkMemory memory = {false, nullptr, 0, 0, 0, 0};

  // One job per file: the memory does not size the chunks, a file is held whole
  if (catalog.get_independent_files())
  {
    memory.unsized = "independent files";
    return memory;
  }

  size_t point_size = catalog.get_point_size();
  memory.ram = getAvailableRAM()*1000000ull;

  // A container is capped by its cgroup: MemAvailable is the host's free memory and overstates it
  unsigned long long limit = getMemoryLimit()*1000000ull;
  if (limit > 0 && limit < memory.ram) memory.ram = limit;

  if (point_size == 0 || memory.ram == 0)
  {
    memory.unsized = memory.ram == 0 ? "available RAM unknown" : "point size unknown";
    return memory;
  }

  // A streamable pipeline never holds the point cloud
  memory.bytes_per_point = pipeline.memory_per_point();
  if (!pipeline.is_streamable()) memory.bytes_per_point += point_size;
  memory.bytes_per_area = pipeline.memory_per_area();
  memory.budget = AUTO_CHUNK_SHARE*(double)memory.ram/MAX(1, concurrent_files);
  memory.known = true;

  return memory;
}

}

#endif
