#ifndef LASRMULTIREADER_H
#define LASRMULTIREADER_H

#include "Stage.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

class Fileio;

class LASRmultireader: public Stage
{
public:
  LASRmultireader();
  LASRmultireader(const LASRmultireader& other);
  ~LASRmultireader();
  bool process(Header*& header) override;
  bool process(Point*& point) override;
  bool process(PointCloud*& las) override;
  bool set_chunk(Chunk& chunk) override;
  bool need_points() const override { return false; };
  bool is_streamable() const override { return true; };
  // A point on the edge shared by two chunks cut from one is read as a core point once, see
  // strict_clip_decide()
  bool is_chunk_agnostic() const override { return true; };
  void clear(bool) override;

  // Per-point ownership under chunk.strict_clip (the cells of FileCollection::partition_ept).
  // A cell owns [xmin, xmax) x [ymin, ymax), closed on the side of the outer boundary
  // catalog_xmax / catalog_ymax, so a point on the seam between two cells belongs to one only.
  enum StrictClipDecision { DROP, CORE, BUFFERED };
  static StrictClipDecision strict_clip_decide(
      double px, double py,
      double xmin, double xmax, double ymin, double ymax,
      double buffer, double catalog_xmax, double catalog_ymax);

protected:
  // One reader per source of the chunk. shared_ptr (not unique_ptr) so a subclass can keep
  // a source open across chunks, e.g. to avoid re-opening the same EPT endpoint every time
  std::vector<std::pair<std::string, std::shared_ptr<Fileio>>> sources;
  virtual bool build_sources(Chunk& chunk) = 0;

private:
  Header* header;
  std::vector<Header> others;
  size_t current_source;
  bool streaming;
  bool chunk_strict_clip;
  double catalog_xmax; // see Chunk::catalog_xmax
  double catalog_ymax;
};

#endif
