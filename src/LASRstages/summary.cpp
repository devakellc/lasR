#include "summary.h"
#include "openmp.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <algorithm>
#include <numeric>
#include <limits>
#include <cmath>

LASRsummary::LASRsummary()
{
  npoints = 0;
  nsingle = 0;
  nwithheld = 0;
  nsynthetic = 0;
  area = 0;
  metrics_engine.set_default_value(std::numeric_limits<float>::quiet_NaN());

  get_synthetic = AttributeAccessor("Synthetic");
  get_withheld = AttributeAccessor("Withheld");
  get_intensity = AttributeAccessor("Intensity");
  get_returnnumber = AttributeAccessor("ReturnNumber");
  get_classification = AttributeAccessor("Classification");
  get_number_of_returns = AttributeAccessor("NumberOfReturns");
}

// Area of the part of the disc of centre (cx, cy) and radius r that lies within the rectangle
// [xmin, xmax] x [ymin, ymax]. In the frame of the centre, a column u of the disc spans
// [-s(u), s(u)] with s(u) = sqrt(r^2 - u^2) and the rectangle keeps [y1, y2] of it, a length of
// c(y2) - c(y1) with c(y) = min(max(y, -s), s) = sign(y) * min(|y|, s). The area is the integral of
// that length over the columns [a, b] shared by the disc and the rectangle.
static double disc_rectangle_area(double cx, double cy, double r, double xmin, double ymin, double xmax, double ymax)
{
  const double pi = 3.14159265358979323846;
  const double a = std::max(xmin - cx, -r);
  const double b = std::min(xmax - cx, r);
  const double y1 = ymin - cy;
  const double y2 = ymax - cy;
  if (r <= 0 || a >= b || y1 >= y2) return 0;

  // Primitive of s(u) and its integral over [lo, hi] within [a, b]
  auto S = [r](double u) { return 0.5 * (u * std::sqrt(std::max(0.0, r * r - u * u)) + r * r * std::asin(std::max(-1.0, std::min(1.0, u / r)))); };
  auto I = [&](double lo, double hi) { lo = std::max(lo, a); hi = std::min(hi, b); return (hi > lo) ? S(hi) - S(lo) : 0.0; };

  // Integral of min(t, s(u)) over [a, b] for t >= 0: s(u) >= t where |u| <= k
  auto M = [&](double t)
  {
    if (t >= r) return I(-r, r);
    double k = std::sqrt(r * r - t * t);
    return t * std::max(0.0, std::min(b, k) - std::max(a, -k)) + I(-r, -k) + I(k, r);
  };

  auto G = [&](double y) { return (y >= 0) ? M(y) : -M(-y); };

  double area = G(y2) - G(y1);
  return std::max(0.0, std::min(area, pi * r * r));
}

bool LASRsummary::set_chunk(Chunk& chunk)
{
  Stage::set_chunk(chunk);

  // Remember which chunk the next row of metrics belongs to, see sort()
  chunk_id = chunk.id;

  // Accumulate the area of each chunk's core extent (buffer excluded) to get
  // the area of the coverage. Used to derive point and pulse density
  // (npoints / area). For files and rectangular queries this is the sum of the
  // bounding boxes, like lidR's density(LAScatalog). For a circular query only
  // the points of the disc of the query are counted (see process()): the
  // readers read that disc (Chunk::query_bounds()), not the disc inscribed in
  // the extent, which is the bounding square of the query clamped to the
  // coverage and is moved and shrunk when the query crosses the coverage edge.
  // The area is therefore the area of the disc of the query that lies within
  // the extent: pi * r^2 for a query within the coverage. An extent can also be
  // inverted when a query lies outside the coverage but within the buffer: it
  // selects no point and adds no area.
  if (chunk.shape == ShapeType::CIRCLE)
  {
    double qxmin, qymin, qxmax, qymax;
    chunk.query_bounds(qxmin, qymin, qxmax, qymax);
    disc_x = (qxmin + qxmax) / 2;
    disc_y = (qymin + qymax) / 2;
    disc_r = (qxmax - qxmin) / 2;
  }

  // A chunk the engine cut from a larger one counts for that one, once: the
  // area must not depend on the parts the engine made of it. Such parts are
  // made of rectangles only (FileCollection::partition_ept()): a circle is
  // never one.
  if (chunk.part_of >= 0)
    parts_area[chunk.part_of] = chunk.part_of_area;
  else if (chunk.shape == ShapeType::CIRCLE)
    area += disc_rectangle_area(disc_x, disc_y, disc_r, xmin, ymin, xmax, ymax);
  else
    area += std::max(0.0, xmax - xmin) * std::max(0.0, ymax - ymin);

  return true;
}

double LASRsummary::total_area() const
{
  double total = area;
  for (const auto& part : parts_area) total += part.second;
  return total;
}

bool LASRsummary::set_parameters(const nlohmann::json& stage)
{
  zwbin = stage.value("zwbin", 2.0);
  iwbin = stage.value("iwbin", 50.0);

  std::vector<std::string> metrics;
  if (stage.contains("metrics")) metrics = get_vector<std::string>(stage.at("metrics"));

  // The name of a metric is the key of its column. A name given twice would add two values per
  // chunk to the same column, which would then have more rows than there are chunk ids.
  std::vector<std::string> unique_metrics;
  for (const auto& name : metrics)
  {
    if (std::find(unique_metrics.begin(), unique_metrics.end(), name) == unique_metrics.end())
      unique_metrics.push_back(name);
  }
  metrics.swap(unique_metrics);

  if (!metrics_engine.parse(metrics, false)) return false;

  for (const auto& name : metrics) this->metrics[name] = {};

  return true;
}

bool LASRsummary::process(Point*& p)
{
  if (p->get_deleted()) return true;
  if (pointfilter.filter(p)) return true;
  // Avoid counting buffer points. The readers flag as buffered the points outside the disc
  // inscribed in the extent, which is not the disc of a query that crosses the coverage edge: a
  // circle is tested on its own disc below, and on the area of interest. A circle is never cut
  // into strict-clip parts, whose seams are the other points the readers flag.
  if ((!circular && p->get_buffered()) || p->inside_buffer(xmin, ymin, xmax, ymax)) return true;
  if (circular)
  {
    // The disc of the query, see set_chunk()
    double dx = p->get_x() - disc_x;
    double dy = p->get_y() - disc_y;
    if (dx * dx + dy * dy > disc_r * disc_r) return true;
  }
  if (!aoi_contains(p->get_x(), p->get_y())) return true;

  npoints++;
  npoints_per_return[get_returnnumber(p)]++;
  npoints_per_class[get_classification(p)]++;

  if (get_number_of_returns(p) == 1) nsingle++;
  if (get_synthetic(p) == 1) nsynthetic++;
  if (get_withheld(p) == 1) nwithheld++;

  //(p->get_scan_direction_flag() == 0) ? npoints_per_sdf.first++ : npoints_per_sdf.second++;

  // Calculate Bin Indices (Integer keys)
  // We divide by width and round to find which "bucket" the point falls into.
  int z_idx = static_cast<int>(std::floor(p->get_z() / zwbin));
  int i_idx = static_cast<int>(std::floor(get_intensity(p) / iwbin));
  zhistogram[z_idx]++;
  ihistogram[i_idx]++;

  if (metrics_engine.active())  cloud.push_back(*p);

  return true;
}

bool LASRsummary::process(PointCloud*& las)
{
  reset_accessors();

  metrics_engine.reset();

  Point* p;
  while (las->read_point())
  {
    p = &las->point;
    process(p);
  }

  record_metrics();

  return true;
}

bool LASRsummary::process_empty()
{
  record_metrics();
  return true;
}

void LASRsummary::record_metrics()
{
  if (metrics_engine.active())
  {
    metric_chunk_ids.push_back(chunk_id);
    for (int i = 0 ; i < metrics_engine.size() ; i++)
    {
      const std::string& name = metrics_engine.get_name(i);
      float val = metrics_engine.get_metric(i, cloud);
      size_t separator = name.find('_');
      std::string function = separator == std::string::npos ? name : name.substr(separator + 1);
      if (cloud.empty() && function == "count") val = 0;
      metrics[name].push_back(val);
    }

    cloud.clear();
  }

}

void LASRsummary::merge(const Stage* other)
{
  const LASRsummary* o = dynamic_cast<const LASRsummary*>(other);

  npoints += o->npoints;
  nsingle += o->nsingle;
  nwithheld += o->nwithheld;
  nsynthetic += o->nsynthetic;
  area += o->area;
  for (const auto& part : o->parts_area) parts_area[part.first] = part.second;

  merge_maps(npoints_per_return, o->npoints_per_return);
  merge_maps(npoints_per_class, o->npoints_per_class);
  merge_maps(npoints_per_sdf, o->npoints_per_sdf);
  merge_maps(zhistogram, o->zhistogram);
  merge_maps(ihistogram, o->ihistogram);

  if (metrics_engine.active())
  {
    metric_chunk_ids.insert(metric_chunk_ids.end(), o->metric_chunk_ids.begin(), o->metric_chunk_ids.end());
    for (const auto& pair : o->metrics)
    {
      const std::string& key = pair.first;
      const std::vector<float>& vec = pair.second;
      metrics[key].insert(metrics[key].end(), vec.begin(), vec.end());
    }
  }
}

void LASRsummary::sort(const std::vector<int>&)
{
  // A later stage can empty a chunk and remove it from the engine's order.
  // Order only the chunks that actually contributed a row to this summary.
  std::vector<size_t> order(metric_chunk_ids.size());
  std::iota(order.begin(), order.end(), 0);
  std::sort(order.begin(), order.end(), [this](size_t a, size_t b)
  {
    return metric_chunk_ids[a] < metric_chunk_ids[b];
  });

  for (auto& pair : metrics)
  {
    std::vector<float> ordered(pair.second.size());
    for (size_t i = 0 ; i < pair.second.size() ; i++) ordered[i] = pair.second[order[i]];
    pair.second.swap(ordered);
  }

  // The ids follow their rows: they keep describing the table, and sorting again changes nothing.
  std::vector<int> ordered_ids(metric_chunk_ids.size());
  for (size_t i = 0 ; i < order.size() ; i++) ordered_ids[i] = metric_chunk_ids[order[i]];
  metric_chunk_ids.swap(ordered_ids);
}

void LASRsummary::merge_maps(std::map<int, uint64_t>& map1, const std::map<int, uint64_t>& map2)
{
  for (const auto& pair : map2)
  {
    int key = pair.first;
    int value = pair.second;
    map1[key] += value;
  }
}

#ifdef USING_R

SEXP LASRsummary::to_R()
{
  bool use_metrics = metrics_engine.active();

  int n = 13;
  if (use_metrics) n++;

  // Create a list
  SEXP list = PROTECT(Rf_allocVector(VECSXP, n)); nsexpprotected++;

  // Create a character vector for the names
  SEXP names = PROTECT(Rf_allocVector(STRSXP, n)); nsexpprotected++;
  SET_STRING_ELT(names, 0, Rf_mkChar("npoints"));
  SET_STRING_ELT(names, 1, Rf_mkChar("nsingle"));
  SET_STRING_ELT(names, 2, Rf_mkChar("nwithheld"));
  SET_STRING_ELT(names, 3, Rf_mkChar("nsynthetic"));
  SET_STRING_ELT(names, 4, Rf_mkChar("npoints_per_return"));
  SET_STRING_ELT(names, 5, Rf_mkChar("npoints_per_class"));
  SET_STRING_ELT(names, 6, Rf_mkChar("z_histogram"));
  SET_STRING_ELT(names, 7, Rf_mkChar("i_histogram"));
  SET_STRING_ELT(names, 8, Rf_mkChar("crs"));
  SET_STRING_ELT(names, 9, Rf_mkChar("epsg"));
  SET_STRING_ELT(names, 10, Rf_mkChar("area"));
  SET_STRING_ELT(names, 11, Rf_mkChar("density"));
  SET_STRING_ELT(names, 12, Rf_mkChar("pulse_density"));
  if (use_metrics) SET_STRING_ELT(names, 13, Rf_mkChar("metrics"));
  Rf_setAttrib(list, R_NamesSymbol, names);

  // BASIC STATS

  SEXP R_npoints = PROTECT(Rf_ScalarReal((double)npoints)); nsexpprotected++;
  SEXP R_nsingle = PROTECT(Rf_ScalarReal((double)nsingle)); nsexpprotected++;
  SEXP R_nwithheld = PROTECT(Rf_ScalarReal((double)nwithheld)); nsexpprotected++;
  SEXP R_nsynthetic = PROTECT(Rf_ScalarReal((double)nsynthetic)); nsexpprotected++;

  // NPOINTS PER <X>

  SEXP R_npoints_per_return = PROTECT(Rf_allocVector(REALSXP, npoints_per_return.size())); nsexpprotected++;
  SEXP R_npoints_per_return_names = PROTECT(Rf_allocVector(STRSXP, npoints_per_return.size())); nsexpprotected++;
  for (size_t i = 0 ; i < npoints_per_return.size() ; i++)
  {
    auto it = npoints_per_return.begin();
    std::advance(it, i);
    std::string num = std::to_string(it->first);
    REAL(R_npoints_per_return)[i] = (double)it->second;
    SET_STRING_ELT(R_npoints_per_return_names, i, Rf_mkChar(num.c_str()));
  }
  Rf_setAttrib(R_npoints_per_return, R_NamesSymbol, R_npoints_per_return_names);

  SEXP R_npoints_per_class = PROTECT(Rf_allocVector(REALSXP, npoints_per_class.size())); nsexpprotected++;
  SEXP R_npoints_per_class_names = PROTECT(Rf_allocVector(STRSXP, npoints_per_class.size())); nsexpprotected++;
  for (size_t i = 0 ; i < npoints_per_class.size() ; i++)
  {
    auto it = npoints_per_class.begin();
    std::advance(it, i);
    std::string num = std::to_string(it->first);
    REAL(R_npoints_per_class)[i] = (double)it->second;
    SET_STRING_ELT(R_npoints_per_class_names, i, Rf_mkChar(num.c_str()));
  }
  Rf_setAttrib(R_npoints_per_class, R_NamesSymbol, R_npoints_per_class_names);

  // HISTOGRAMS

  int hmin, hmax, nbins;

  if (zhistogram.size() > 1)
  {
    hmin = zhistogram.begin()->first;
    hmax = (--zhistogram.end())->first;
    nbins = (hmax-hmin+1);
  }
  else
  {
    hmin = zhistogram.empty() ? 0 : zhistogram.begin()->first;
    hmax = hmin;
    nbins = 1;
  }
  SEXP R_zhistogram = PROTECT(Rf_allocVector(REALSXP, nbins)); nsexpprotected++;
  SEXP R_zhistogram_names = PROTECT(Rf_allocVector(STRSXP, nbins)); nsexpprotected++;
  for (auto i = 0 ; i < nbins ; i++)
  {
    int key = hmin + i;
    std::string num = std::to_string(key*zwbin);
    SET_STRING_ELT(R_zhistogram_names, i, Rf_mkChar(num.c_str()));
    if (zhistogram.find(key) != zhistogram.end())
      REAL(R_zhistogram)[i] = (double)zhistogram[key];
    else
      REAL(R_zhistogram)[i] = 0;
  }
  Rf_setAttrib(R_zhistogram, R_NamesSymbol, R_zhistogram_names);

  if (ihistogram.size() > 1)
  {
    hmin = ihistogram.begin()->first;
    hmax = (--ihistogram.end())->first;
    nbins = (hmax-hmin+1);
  }
  else
  {
    hmin = ihistogram.empty() ? 0 : ihistogram.begin()->first;
    hmax = hmin;
    nbins = 1;
  }
  SEXP R_ihistogram = PROTECT(Rf_allocVector(REALSXP, nbins)); nsexpprotected++;
  SEXP R_ihistogram_names = PROTECT(Rf_allocVector(STRSXP, nbins)); nsexpprotected++;
  for (auto i = 0 ; i < nbins ; i++)
  {
    int key = hmin + i;
    std::string num = std::to_string(key*iwbin);
    SET_STRING_ELT(R_ihistogram_names, i, Rf_mkChar(num.c_str()));
    if (ihistogram.find(key) != ihistogram.end())
      REAL(R_ihistogram)[i] = (double)ihistogram[key];
    else
      REAL(R_ihistogram)[i] = 0;
  }
  Rf_setAttrib(R_ihistogram, R_NamesSymbol, R_ihistogram_names);

  // CRS

  std::string wkt = crs.get_wkt();
  SEXP R_wkt = PROTECT(Rf_allocVector(STRSXP, 1)); nsexpprotected++;
  SET_STRING_ELT(R_wkt, 0, Rf_mkCharLen(wkt.c_str(), wkt.length()));

  SEXP R_epsg = PROTECT(Rf_ScalarInteger(crs.get_epsg())); nsexpprotected++;

  // DENSITY
  // Point density = npoints / area. Pulse density = first returns / area,
  // where the first-return count (ReturnNumber == 1) is the number of pulses.

  uint64_t first_returns = npoints_per_return.count(1) ? npoints_per_return.at(1) : 0;
  double covered = total_area();
  double density = (covered > 0) ? (double)npoints / covered : 0;
  double pulse_density = (covered > 0) ? (double)first_returns / covered : 0;

  SEXP R_area = PROTECT(Rf_ScalarReal(covered)); nsexpprotected++;
  SEXP R_density = PROTECT(Rf_ScalarReal(density)); nsexpprotected++;
  SEXP R_pulse_density = PROTECT(Rf_ScalarReal(pulse_density)); nsexpprotected++;

  // Assign the elements to the list
  SET_VECTOR_ELT(list, 0, R_npoints);
  SET_VECTOR_ELT(list, 1, R_nsingle);
  SET_VECTOR_ELT(list, 2, R_nwithheld);
  SET_VECTOR_ELT(list, 3, R_nsynthetic);
  SET_VECTOR_ELT(list, 4, R_npoints_per_return);
  SET_VECTOR_ELT(list, 5, R_npoints_per_class);
  SET_VECTOR_ELT(list, 6, R_zhistogram);
  SET_VECTOR_ELT(list, 7, R_ihistogram);
  SET_VECTOR_ELT(list, 8, R_wkt);
  SET_VECTOR_ELT(list, 9, R_epsg);
  SET_VECTOR_ELT(list, 10, R_area);
  SET_VECTOR_ELT(list, 11, R_density);
  SET_VECTOR_ELT(list, 12, R_pulse_density);

  // Metrics

  if (use_metrics)
  {
    int ncols = metrics.size();
    int nrows = metrics.begin()->second.size();

    SEXP df = PROTECT(Rf_allocVector(VECSXP, ncols)); nsexpprotected++;
    SEXP colnames = PROTECT(Rf_allocVector(STRSXP, ncols)); nsexpprotected++;

    int colIdx = 0;
    for (const auto& kv : metrics)
    {
      const std::string& name = kv.first;
      const std::vector<float>& data = kv.second;

      SEXP vec = PROTECT(Rf_allocVector(REALSXP, nrows)); nsexpprotected++;
      for (int i = 0; i < nrows; ++i) { REAL(vec)[i] = std::isnan(data[i]) ? NA_REAL : data[i]; }

      SET_STRING_ELT(colnames, colIdx, Rf_mkChar(name.c_str()));
      SET_VECTOR_ELT(df, colIdx, vec);

      colIdx++;
    }

    Rf_setAttrib(df, R_ClassSymbol, Rf_ScalarString(Rf_mkChar("data.frame")));
    Rf_setAttrib(df, R_NamesSymbol, colnames);

    // Name the rows (see https://stackoverflow.com/questions/37069149/creating-a-r-data-frame-in-c-c)
    SEXP rnms = PROTECT(Rf_allocVector(INTSXP, 2)); nsexpprotected++;
    INTEGER(rnms)[0] = NA_INTEGER;
    INTEGER(rnms)[1] = -nrows;
    Rf_setAttrib(df, R_RowNamesSymbol, rnms);

    SET_VECTOR_ELT(list, 13, df);
  }

  return list;
}

#endif

nlohmann::json LASRsummary::to_json() const
{
  nlohmann::json data;

  bool use_metrics = metrics_engine.active();

  // Add basic stats
  data["npoints"] = npoints;
  data["nsingle"] = nsingle;
  data["nwithheld"] = nwithheld;
  data["nsynthetic"] = nsynthetic;

  // Convert maps to JSON objects
  data["npoints_per_return"] = nlohmann::json(npoints_per_return);
  data["npoints_per_class"] = nlohmann::json(npoints_per_class);

  // Convert zhistogram and ihistogram to JSON arrays
  data["z_histogram"] = nlohmann::json::array();
  for (const auto& [key, value] : zhistogram) {
    data["z_histogram"].push_back({{"bin", key}, {"count", value}});
  }

  data["i_histogram"] = nlohmann::json::array();
  for (const auto& [key, value] : ihistogram) {
    data["i_histogram"].push_back({{"bin", key}, {"count", value}});
  }

  // Add CRS details as a nested object
  nlohmann::json crs_obj;
  crs_obj["wkt"] = crs.get_wkt();
  crs_obj["epsg"] = crs.get_epsg();
  data["crs"] = crs_obj;

  // Density: point density = npoints / area; pulse density = first returns
  // (ReturnNumber == 1) / area.
  uint64_t first_returns = npoints_per_return.count(1) ? npoints_per_return.at(1) : 0;
  double covered = total_area();
  data["area"] = covered;
  data["density"] = (covered > 0) ? (double)npoints / covered : 0;
  data["pulse_density"] = (covered > 0) ? (double)first_returns / covered : 0;

  // Add metrics if active
  if (use_metrics) {
    nlohmann::json metricsJson;
    for (const auto& [metricName, values] : metrics) {
      metricsJson[metricName] = values;
    }
    data["metrics"] = metricsJson;
  }

  // Return the data wrapped with the stage name (following same pattern as other stages)
  return {{"summary", data}};
}

void LASRsummary::reset_accessors()
{
  get_withheld.reset();
  get_synthetic.reset();
  get_intensity.reset();
  get_returnnumber.reset();
  get_classification.reset();
  get_number_of_returns.reset();
}

