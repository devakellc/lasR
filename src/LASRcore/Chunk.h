#ifndef CHUNK_H
#define CHUNK_H

#include "CRS.h"
#include "Shape.h"
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>

struct Chunk
{
  Chunk()
  {
    clear();
  };

  bool is_empty()
  {
    return main_files.empty();
  }

  void clear()
  {
    xmin = 0;
    ymin = 0;
    xmax = 0;
    ymax = 0;
    id = 0;
    shape = ShapeType::UNKNOWN;
    crs = CRS();
    aoi = nullptr;
    buffer = 0;
    process = true;
    is_query = false;
    buffer_from_flag = false;
    footprint.coordinates.clear();
    qxmin = 0;
    qymin = 0;
    qxmax = 0;
    qymax = 0;
    strict_clip = false;
    catalog_xmax = 0;
    catalog_ymax = 0;
    part_of = -1;
    part_of_area = 0;
    name.clear();
    main_files.clear();
    neighbour_files.clear();
  };

  // The region this chunk was asked for, as it reached the collection: xmin..ymax above are clamped
  // to the extent of the files, which would move and shrink a circle reaching past the data. A chunk
  // that is a whole file was asked for nothing: it reads its own bounds.
  void query_bounds(double& bxmin, double& bymin, double& bxmax, double& bymax) const
  {
    bxmin = is_query ? qxmin : xmin;
    bymin = is_query ? qymin : ymin;
    bxmax = is_query ? qxmax : xmax;
    bymax = is_query ? qymax : ymax;
  };

  // For a stage that moves the points (transform_with() with a matrix, transform_crs()), before it
  // rewrites xmin..ymax and the buffer for them. The region the chunk was asked for is where the
  // points were read: in the coordinates they are moved to it is at best an approximation (a circle
  // reprojected is not a circle, and a coordinate rounded to its new storage unit lands a hair away
  // from where an exact move would put it). Every reader flags the buffer points against that region
  // before anything moves them, and from now on the stages tell the buffer points by that flag
  // (Stage::is_buffer_point()), whatever moves follow. The region itself is left in q*, but for the
  // rasters, which mask a circular chunk to its circle when they strip the buffer (Raster::write()).
  // A circle that the move keeps a circle ('keeps_circle': a translation, a rotation, a uniform
  // scaling, a reflection) stays one, moved by move_query() once xmin..ymax are. Any other becomes
  // the outline of the circle that was asked for, as far as the files and the buffer reach, for the
  // stage to move with the points (footprint), and the chunk stops being a circle.
  void start_move(bool keeps_circle)
  {
    buffer_from_flag = true;
    if (shape != ShapeType::CIRCLE || keeps_circle) return;

    double bxmin, bymin, bxmax, bymax;
    query_bounds(bxmin, bymin, bxmax, bymax);

    const int n = 720; // the chords stay within a hundred-thousandth of the radius from the circle
    const double pi = std::acos(-1.0);
    const double cx = (bxmin + bxmax) / 2;
    const double cy = (bymin + bymax) / 2;
    const double radius = (bxmax - bxmin) / 2;

    // A circle reaching far past the files would have its outline where a projection may not be
    // defined. No point lies there, so the outline follows the extent of the files and of the buffer
    footprint.coordinates.clear();
    for (int i = 0; i < n; ++i)
    {
      double x = cx + radius * std::cos(2 * pi * i / n);
      double y = cy + radius * std::sin(2 * pi * i / n);
      x = std::min(std::max(x, xmin - buffer), xmax + buffer);
      y = std::min(std::max(y, ymin - buffer), ymax + buffer);
      footprint.push_back(PointXY(x, y));
    }

    shape = ShapeType::RECTANGLE;
  };

  // For a stage whose move keeps a circle a circle (see start_move()), once it has rewritten
  // xmin..ymax for the points: the circle the chunk was asked for follows, so that the rasters mask
  // the moved circle as they mask any other. It is moved by its centre and its radius, with the move
  // taken as linear around the centre and measured over 'step'. Moving the corners of its box
  // instead would enlarge it under a rotation. 'move(x, y)' moves one point and returns false when
  // it cannot: the circle is then the one inscribed in the moved chunk.
  template <typename Move> void move_query(Move&& move, double step)
  {
    if (!is_query || shape != ShapeType::CIRCLE) return;

    double cx = (qxmin + qxmax) / 2;
    double cy = (qymin + qymax) / 2;
    double radius = (qxmax - qxmin) / 2;

    qxmin = xmin;
    qymin = ymin;
    qxmax = xmax;
    qymax = ymax;

    if (step <= 0) return;

    double ux = cx + step;
    double uy = cy;
    double vx = cx;
    double vy = cy + step;
    if (!move(cx, cy) || !move(ux, uy) || !move(vx, vy)) return;

    // The radius of the moved circle is the radius times the gain of the map [a b; c d], its largest
    // singular value. That map is the sum of a scaled rotation and of a scaled reflection, and its
    // largest singular value is the sum of their two scales, whether it flips the orientation or
    // not: for a map that keeps circles one of them is 0, and the other is the scale of the map. The
    // height of the region is the height of the moved circle itself
    double a = (ux - cx) / step;
    double b = (vx - cx) / step;
    double c = (uy - cy) / step;
    double d = (vy - cy) / step;
    double gain = std::hypot((a + d) / 2, (c - b) / 2) + std::hypot((a - d) / 2, (c + b) / 2);
    double hwidth = radius * gain;
    double hheight = radius * std::hypot(c, d);
    if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(hwidth) || !std::isfinite(hheight)) return;

    qxmin = cx - hwidth;
    qymin = cy - hheight;
    qxmax = cx + hwidth;
    qymax = cy + hheight;
  };

  // # nocov start
  void dump() const
  {
    printf("name: %s\n", name.c_str());
    printf("bbox %.1lf %.1lf %.1lf %.1lf\n", xmin, ymin, xmax, ymax);
    printf("buffer %.1lf\n", buffer);
    printf("Files:\n");
    for (const auto& file : main_files) printf("  %s\n", file.c_str());
    printf("Neighbour:\n");
    for (const auto& file : neighbour_files) printf("  %s\n", file.c_str());
  };
  // # nocov end

  double xmin;
  double ymin;
  double xmax;
  double ymax;
  double buffer;
  bool process;
  int id;
  ShapeType shape;
  CRS crs;
  std::shared_ptr<const PolygonShape> aoi; // area of interest clipping the chunk, null when there is none
  bool is_query;      // the chunk comes from a query; the region it was asked for is q* below
  bool buffer_from_flag; // a stage moved the points: the buffer points are told by the flag their reader set, see start_move()
  PolygonXY footprint;   // outline of the requested circle once a move made it something else than a circle, in the coordinates of the next stages, see start_move(). Empty otherwise
  double qxmin;       // the query's own rectangle, before the clamp to the extent of the files, where
  double qymin;       // the points were read: a move leaves it there, but for a circle it keeps a
  double qxmax;       // circle (move_query())
  double qymax;
  bool strict_clip;
  // Outer boundary at/beyond which strict_clip_decide treats
  // px == xmax as CORE (the "rightmost cell carve-out"). For
  // catalog-wide reads this equals the catalog's xmax/ymax; for
  // AOI-derived sub-queries it's the clamped AOI bbox (so
  // partitioned and un-partitioned AOI reads agree on
  // boundary-coincident points).
  double catalog_xmax;
  double catalog_ymax;
  // A chunk the engine cut from a chunk the user asked for (FileCollection::partition_ept) is a
  // part of it: part_of is the rank of that chunk, -1 for a chunk that is nobody's part, and
  // part_of_area the area of its extent. A stage that accounts for the extent of the chunks
  // counts the whole, once, instead of the parts it happens to be given: some are never made
  // (a cell without a point, or that misses the area of interest).
  int part_of;
  double part_of_area;
  std::string name;
  std::vector<std::string> main_files;
  std::vector<std::string> neighbour_files;
};

#endif
