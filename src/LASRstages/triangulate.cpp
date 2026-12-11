#include <algorithm>
#include <cmath>
#include <random>
#include <utility>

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

  // Values interpolated in the triangles that are too thin to be trusted (see below): index in res
  // and value
  std::vector<std::pair<size_t, double>> weak;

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

    // Delaunator uses jittered XY coordinates, but interpolation uses the
    // original points. A triangle can therefore have zero area here, causing
    // division by zero and invalid heights. Ignore it without overwriting
    // values supplied by a neighbouring, non-degenerate triangle.
    double area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (area == 0) continue;

    // The area is rarely exactly zero with real coordinates. x = scale*X + offset is rounded, so
    // three collinear points of a UTM file make a triangle about 1e-9 m thick, and a vertex one
    // quantum off a line makes one a few hundredths of a millimetre thick. TriangleXYZ::contains()
    // accepts every point within sqrt(EPSILON) = 0.14 mm of an edge, so a triangle thinner than
    // that also gets points that belong to its neighbours and extrapolates them: the Z difference
    // of its vertices is multiplied by up to 100000. Two rules keep every value valid and discard
    // no point:
    // - a value stays in the Z range of the three vertices, as it does inside any triangle;
    // - a triangle thinner than that tolerance gives a value only where no other triangle does.
    bool thin = area * area <= EPSILON * triangle.square_max_edge_size();
    double zmin = std::min({a.z, b.z, c.z});
    double zmax = std::max({a.z, b.z, c.z});
    auto store = [&](size_t k, double z)
    {
      if (!std::isfinite(z)) return;
      z = std::clamp(z, zmin, zmax);
      if (!thin) { res[k] = z; return; }
      #pragma omp critical (triangulate_weak)
      weak.emplace_back(k, z);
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
            if (cell != -1) store(cell, p.z);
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
          store(pt.i, p.z);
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

  // 2. the thin triangles fill what no other triangle interpolated
  for (const auto& value : weak)
  {
    if (res[value.first] == NA_F64) res[value.first] = value.second;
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

  #pragma omp critical (write_triangulation)
  {
    vector.write(triangles);
  }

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
