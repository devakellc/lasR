#ifndef CHUNK_H
#define CHUNK_H

#include "CRS.h"
#include "Shape.h"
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
    qxmin = 0;
    qymin = 0;
    qxmax = 0;
    qymax = 0;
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

  // For a stage that moves the points and has just rewritten xmin..ymax for them. The region the
  // chunk was asked for has to follow: the stages downstream tell the buffer points from it and the
  // rasters locate their circular mask in it. Only a circle differs from its clamped box within the
  // extent of the files, so any other shape simply follows the moved chunk. A circle is moved by its
  // centre and its radius, with the move taken as linear around the centre and measured over 'step'.
  // Moving the corners of its box instead would enlarge it under a rotation and reach far outside
  // the files, where a projection may not be defined. 'move(x, y)' moves one point and returns false
  // when it cannot: the circle then follows the moved chunk too.
  template <typename Move> void move_query(Move&& move, double step)
  {
    if (!is_query) return;

    double cx = (qxmin + qxmax) / 2;
    double cy = (qymin + qymax) / 2;
    double radius = (qxmax - qxmin) / 2;

    qxmin = xmin;
    qymin = ymin;
    qxmax = xmax;
    qymax = ymax;

    if (shape != ShapeType::CIRCLE || !(step > 0)) return;

    double ux = cx + step;
    double uy = cy;
    double vx = cx;
    double vy = cy + step;
    if (!move(cx, cy) || !move(ux, uy) || !move(vx, vy)) return;

    // A linear map turns the circle into an ellipse, and what the stages rebuild from the region is
    // a circle: centred on the box, of radius half its width, cut to the height of the box. That
    // circle has to cover the ellipse, so its radius is the semi-major axis of the ellipse and not
    // half the width of its box: a tilted ellipse reaches further along its own axis than along x
    // or y. The semi-major axis is the radius times the largest singular value of the map
    // [a b; c d]. That map is the sum of a scaled rotation and of a scaled reflection, and its
    // largest singular value is the sum of their two scales, whether it flips the orientation or
    // not. The height of the box is the height of the ellipse itself
    double a = (ux - cx) / step;
    double b = (vx - cx) / step;
    double c = (uy - cy) / step;
    double d = (vy - cy) / step;
    double hwidth = radius * (std::hypot((a + d) / 2, (c - b) / 2) + std::hypot((a - d) / 2, (c + b) / 2));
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
  double qxmin;       // the query's own rectangle, before the clamp to the extent of the files
  double qymin;
  double qxmax;
  double qymax;
  std::string name;
  std::vector<std::string> main_files;
  std::vector<std::string> neighbour_files;
};

#endif
