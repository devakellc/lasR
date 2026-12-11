#include <algorithm>
#include <cmath>
#include <limits>
#include <random>

#include "triangulate.h"
#include "transformcrs.h"
#include "Raster.h"
#include "Shape.h"
#include "openmp.h"
#include "NA.h"

#include "FastGridPartition2D.h"

#include "delaunator/delaunator.hpp"

LASRtriangulate::LASRtriangulate()
{
  d = nullptr;
  vector.set_geometry_type(wkbMultiPolygon25D);
}

bool LASRtriangulate::set_parameters(const nlohmann::json& stage)
{
  double max_edge = stage.at("max_edge");
  use_attribute = stage.at("use_attribute");

  keep_large = max_edge < 0;
  trim = max_edge*max_edge;

  return true;
}

bool LASRtriangulate::process(PointCloud*& las)
{
  progress->reset();
  progress->set_prefix("Delaunay triangulation");
  progress->set_total(0);
  progress->show();

  AttributeAccessor accessor(use_attribute);

  // Add an angstrom of noise to fix #217
  // Honnextly I don't now why.
  std::default_random_engine gen(std::random_device{}());
  std::normal_distribution<double> noise(0.0, 1e-10);

  // For numerical stability
  double xoffset = (las->header->min_x+las->header->max_x)/2;
  double yoffset = (las->header->min_y+las->header->max_y)/2;

  Point* p;
  while (las->read_point())
  {
    p = &las->point;
    if (pointfilter.filter(p)) continue;
    coords.push_back(p->get_x() - xoffset + noise(gen));
    coords.push_back(p->get_y() - yoffset + noise(gen));
    // Downstream stages can edit, reorder or compact the point cloud. Keep
    // the mesh vertices and interpolation values independent of that storage.
    vertices.emplace_back(p->get_x(), p->get_y(), p->get_z());
    values.push_back(accessor(p));
  }

  // Other stage that use the triangulation should handle d == nullptr
  if (coords.size() < 6) return true;

  try
  {
    d = new delaunator::Delaunator(coords);
  }
  catch(const std::exception& e)
  {
    last_error = std::string("In delaunator: ") + e.what();
    progress->done();
    return false;
  }

  progress->done();

  return true;
}

bool LASRtriangulate::interpolate(std::vector<double>& res, PointCloud* las, const Raster* raster)
{
  int n = (raster == nullptr) ? las->npoints : raster->get_ncells();
  res.resize(n);
  std::fill(res.begin(), res.end(), NA_F64);

  if (d == nullptr) return true;
  if (res.size() == 0) return true; // Fix #40

  progress->reset();
  progress->set_total(d->triangles.size()/3);
  progress->set_prefix("Interpolation");
  progress->set_ncpu(ncpu);
  progress->show();

  // The next for loop is at the level a nested parallel region. Printing the progress bar
  // is not thread safe. We first check that we are in outer thread 0
  bool main_thread = omp_get_thread_num() == 0;

  FastGridPartition2D index;
  if (raster == nullptr) index = FastGridPartition2D(*las);

  // Values extrapolated from a triangle that does not contain their point (see below). Each thread
  // fills its own list.
  struct Extrapolated
  {
    size_t k;               // index in res
    double weight;          // smallest barycentric weight of the point in the triangle, negative
    unsigned int triangle;  // index of the triangle in d->triangles
    double z;               // value, clamped to the Z range of the vertices
  };
  std::vector<std::vector<Extrapolated>> extrapolated(std::max(ncpu, 1));

  // Unit roundoff of a double
  const double u = std::numeric_limits<double>::epsilon() / 2;

  // 1. loop through the triangles, search the points inside triangle, interpolate
  #pragma omp parallel for num_threads(ncpu)
  for (unsigned int i = 0 ; i < d->triangles.size() ; i+=3)
  {
    if (progress->interrupted()) continue;

    size_t ia = d->triangles[i];
    size_t ib = d->triangles[i+1];
    size_t ic = d->triangles[i+2];
    PointXYZ a = vertices[ia];
    PointXYZ b = vertices[ib];
    PointXYZ c = vertices[ic];
    a.z = values[ia];
    b.z = values[ib];
    c.z = values[ic];

    TriangleXYZ triangle(a, b, c);

    // Delaunator uses jittered XY coordinates, but interpolation uses the original points: three
    // collinear points, or two at the same XY, can make a triangle here. Interpolating in it divides
    // by zero, or by rounding noise: x = scale*X + offset is rounded, so three collinear points of a
    // UTM file make a triangle about 1e-9 m thick rather than flat. A triangle whose doubled area is
    // within the error that rounding can make on it is ignored, without overwriting the values of a
    // neighbouring triangle. Bound: each coordinate is off by at most 3u*M (scale stored as a double,
    // product, sum), M the largest coordinate of the triangle, so an edge component by 6u*M, which
    // moves the cross product of two edges at most L long, L the longest edge, by at most
    // 4*sqrt(2)*3u*M*L < 17u*M*L; computing the cross product adds at most 6u*L^2. The bound is
    // relative to the magnitude of the coordinates: the same in metres, feet or degrees.
    double area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    double L = std::sqrt(triangle.square_max_edge_size());
    double M = std::max({std::abs(a.x), std::abs(a.y), std::abs(b.x), std::abs(b.y), std::abs(c.x), std::abs(c.y)});
    if (std::abs(area) <= 17 * u * L * (M + L)) continue;

    // TriangleXYZ::contains() also accepts the points within sqrt(EPSILON) of an edge. That tolerance
    // is in coordinate units: 0.14 mm in metres, about 15 m in degrees, where it accepts the whole
    // bounding box of a triangle. Such a point is extrapolated, and a triangle thinner than that
    // distance multiplies the Z differences of its vertices by the ratio of the two (three points of
    // a 1 cm grid can make a triangle 3 m long and 0.03 mm thick). Whether the triangle contains the
    // point is told by its barycentric weights, which do not depend on the unit. So:
    // - a value stays in the Z range of the three vertices, as it does inside any triangle;
    // - the value of a triangle that contains the point is stored;
    // - an extrapolated value only fills a point that no triangle contains (a point just outside the
    //   hull), from the triangle that extrapolates it the least (see 2.).
    double zmin = std::min({a.z, b.z, c.z});
    double zmax = std::max({a.z, b.z, c.z});
    std::vector<Extrapolated>& outside = extrapolated[omp_get_thread_num()];
    auto store = [&](size_t k, double x, double y, double z)
    {
      if (!std::isfinite(z)) return;
      z = std::clamp(z, zmin, zmax);
      double wb = ((x - a.x) * (c.y - a.y) - (y - a.y) * (c.x - a.x)) / area;
      double wc = ((y - a.y) * (b.x - a.x) - (x - a.x) * (b.y - a.y)) / area;
      double weight = std::min({1 - wb - wc, wb, wc});
      if (weight >= 0)
        res[k] = z;
      else
        outside.push_back({k, weight, i, z});
    };

    // Interpolate in this triangle if the longest edge fulfill requirements
    bool keep_triangle = (keep_large) ? triangle.square_max_edge_size() > trim : triangle.square_max_edge_size() < trim;
    if (trim == 0 || keep_triangle)
    {
      if (raster)
      {
        // Generate the raster points in this triangle
        double xres = raster->get_xres();
        double yres = raster->get_yres();
        double minx = ROUNDANY(triangle.xmin(), xres) - 0.5 * xres;
        double miny = ROUNDANY(triangle.ymin(), yres) - 0.5 * yres;
        double maxx = ROUNDANY(triangle.xmax(), xres) + 0.5 * xres;
        double maxy = ROUNDANY(triangle.ymax(), yres) + 0.5 * yres;

        for (double x = minx ; x <= maxx ; x += xres)
        {
          for (double y = miny ; y <= maxy ; y += yres)
          {
            if (!triangle.contains({x,y})) continue;

            PointXYZ p(x,y);
            triangle.linear_interpolation(p);

            int cell = raster->cell_from_xy(x,y);
            if (cell != -1) store(cell, x, y, p.z);
          }
        }
      }
      else
      {
        std::vector<PointXYI> points;
        index.lookup<TriangleXYZ>(triangle, points);

        for (auto& pt : points)
        {
          PointXYZ p(pt.x, pt.y);
          triangle.linear_interpolation(p);
          store(pt.i, pt.x, pt.y, p.z);
        }
      }
    }

    if (main_thread)
    {
      // can only be called in outer thread 0 AND is internally thread safe being called only in outer thread 0
      #pragma omp critical
      {
        (*progress)++;
        progress->show();
      }
    }
  }

  // 2. a point that no triangle contains takes the value extrapolated the least (the largest
  // smallest weight), the order of the triangles breaking ties, so that the result does not depend
  // on the order in which the threads ran
  std::vector<Extrapolated>& all = extrapolated[0];
  for (size_t t = 1 ; t < extrapolated.size() ; t++)
  {
    all.insert(all.end(), extrapolated[t].begin(), extrapolated[t].end());
    std::vector<Extrapolated>().swap(extrapolated[t]);
  }

  std::sort(all.begin(), all.end(), [](const Extrapolated& p, const Extrapolated& q)
  {
    if (p.k != q.k) return p.k < q.k;
    if (p.weight != q.weight) return p.weight > q.weight;
    return p.triangle < q.triangle;
  });

  for (size_t j = 0 ; j < all.size() ; j++)
  {
    if (j > 0 && all[j].k == all[j-1].k) continue;
    if (res[all[j].k] == NA_F64) res[all[j].k] = all[j].z;
  }

  progress->done();

  return true;
}

bool LASRtriangulate::contour(std::vector<Edge>& e) const
{
  // d is nullptr if the triangulation was not computed because we do not have enough points.
  // In this case 'contour' should not fail
  if (d == nullptr) return true; // # nocov

  std::unordered_set<Edge> edges;

  progress->reset();
  progress->set_prefix("Delaunay contours");
  progress->set_total(d->triangles.size()/3);
  progress->set_ncpu(ncpu);
  progress->show();

  // The next for loop is at the level a nested parallel region. Printing the progress bar
  // is not thread safe. We first check that we are in outer thread 0
  bool main_thread = omp_get_thread_num() == 0;

  #pragma omp parallel for num_threads(ncpu)
  for (unsigned int i = 0 ; i < d->triangles.size() ; i+=3)
  {
    if (progress->interrupted()) continue;

    TriangleXYZ triangle(vertices[d->triangles[i]],
                         vertices[d->triangles[i+1]],
                         vertices[d->triangles[i+2]]);

    bool keep_triangle = (keep_large) ? triangle.square_max_edge_size() > trim : triangle.square_max_edge_size() < trim;
    if (trim == 0 || keep_triangle)
    {
      triangle.make_clock_wise();

      Edge AB = {triangle.A, triangle.B};
      Edge BC = {triangle.B, triangle.C};
      Edge CA = {triangle.C, triangle.A};

      #pragma omp critical
      {
        if (edges.count(AB) > 0) edges.erase(AB); else edges.insert(AB);
        if (edges.count(BC) > 0) edges.erase(BC); else edges.insert(BC);
        if (edges.count(CA) > 0) edges.erase(CA); else edges.insert(CA);
      }
    }

    if (main_thread)
    {
      #pragma omp critical
      {
        // can only be called in outer thread 0 AND is internally thread safe being called only in outer thread 0
        (*progress)++;
        progress->show();
      }
    }
  }

  for (const auto& elmt : edges) e.push_back(elmt);

  return true;
}

bool LASRtriangulate::usable_by(const Stage* consumer, const std::list<std::unique_ptr<Stage>>& pipeline) const
{
  bool built = false;

  for (const auto& stage : pipeline)
  {
    if (stage.get() == consumer) break;

    if (stage.get() == this)
    {
      built = true;
    }
    else if (built && dynamic_cast<const LASRtransformcrs*>(stage.get()) != nullptr)
    {
      // The consumer and its output are in the target CRS, the vertices are still in the source
      // one: nothing would match, without an error
      last_error = "'" + consumer->get_name() + "' cannot use a triangulation built before transform_crs(): the mesh keeps the coordinates of the source CRS. Add a new triangulate() stage after transform_crs()";
      return false;
    }
  }

  return true;
}

bool LASRtriangulate::write()
{
  if (ofile.empty()) return true;

  // Fewer than 3 points were selected: there is no triangulation and nothing to write
  if (d == nullptr) return true;

  progress->set_total(d->triangles.size()/3);
  progress->set_prefix("Write triangulation");
  progress->show();

  auto start_time = std::chrono::high_resolution_clock::now();

  std::vector<TriangleXYZ> triangles;

  for (unsigned int i = 0 ; i < d->triangles.size(); i+=3)
  {
    TriangleXYZ triangle(vertices[d->triangles[i]],
                         vertices[d->triangles[i+1]],
                         vertices[d->triangles[i+2]]);

    bool keep_triangle = (keep_large) ? triangle.square_max_edge_size() > trim : triangle.square_max_edge_size() < trim;
    if (trim == 0 || keep_triangle)
    {
      triangle.make_clock_wise();
      triangles.push_back(triangle);
    }

    (*progress)++;
    progress->show();
    if (progress->interrupted()) break;
  }

  progress->done();

  bool success;

  #pragma omp critical (write_triangulation)
  {
    success = vector.write(triangles);
  }

  if (!success) return false;

  if (verbose)
  {
    // # nocov start
    auto end_time = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time);
    float second = (float)duration.count()/1000.0f;
    print("  Writing Delaunay triangulation took %.2f sec\n", second);
    // # nocov end
  }

  return true;
}

void LASRtriangulate::clear(bool last)
{
  delete d;
  d = nullptr;
  coords.clear();
  vertices.clear();
  values.clear();
}
