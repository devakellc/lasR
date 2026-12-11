#include "Raster.h"
#include "NA.h"

#include "print.h"

#include <cmath>

// Default constructor creates a Raster from (0,0) to (0,0) with a resolution of 0
// GDALdataset is NOT initialized.
// data is NOT initialized
Raster::Raster() : Grid(), GDALdataset()
{
  extent[0] = this->xmin;
  extent[1] = this->ymin;
  extent[2] = this->xmax;
  extent[3] = this->ymax;

  buffer = 0;
  circular = false;

  GDALdataset::set_raster(0, 0, 0, 0, 0);
  nodata  = NA_F32_RASTER;
}

// Constructor from bounding box and resolution. Can assign a number of bands.
// GDALdataset is NOT initialized.
// data is NOT initialized
Raster::Raster(double xmin, double ymin, double xmax, double ymax, double res, int layers) : Grid (xmin, ymin, xmax, ymax, res), GDALdataset()
{
  extent[0] = this->xmin;
  extent[1] = this->ymin;
  extent[2] = this->xmax;
  extent[3] = this->ymax;

  buffer = 0;
  circular = false;

  GDALdataset::set_raster(this->xmin, this->ymax, this->ncols, this->nrows, this->xres);
  set_nbands(layers);
  nodata = NA_F32_RASTER;
}

// Copy constructor creates a Raster identical to the input but the underlying GDALDataset
// is not initialized and there is no file name associated to the new raster.
Raster::Raster(const Raster& raster) : Grid(raster), GDALdataset()
{
  extent[0] = this->xmin;
  extent[1] = this->ymin;
  extent[2] = this->xmax;
  extent[3] = this->ymax;

  GDALdataset::set_raster(this->xmin, this->ymax, this->ncols, this->nrows, this->xres);
  buffer = raster.buffer;
  circular = raster.circular;
  circle_center_col = raster.circle_center_col;
  circle_center_row = raster.circle_center_row;
  circle_hwidth = raster.circle_hwidth;
  aoi = raster.aoi;
  footprint = raster.footprint;
  set_nbands(raster.nBands);
  band_names = raster.band_names;
  nodata = raster.nodata;
  oSRS = raster.oSRS;
}

// Copy constructor with bounding box. Creates a raster identical to the input
// (same number of bands, crs, band names, etc.) but with an extent that is different.
Raster::Raster(const Raster& raster, const Chunk& chunk) : Grid (chunk.xmin, chunk.ymin, chunk.xmax, chunk.ymax, raster.get_xres()), GDALdataset()
{
  extent[0] = this->xmin;
  extent[1] = this->ymin;
  extent[2] = this->xmax;
  extent[3] = this->ymax;

  GDALdataset::set_raster(this->xmin, this->ymax, this->ncols, this->nrows, this->xres);
  set_nbands(raster.nBands);
  band_names = raster.band_names;
  nodata = raster.nodata;
  oSRS = raster.oSRS;

  set_chunk(chunk); // #15 resize the grid including the buffer
}

bool Raster::read_file(bool inspection, int band_index)
{
  if (!GDALdataset::read_file())
  {
    return false;
  }

  if (!is_raster())
  {
    last_error = "This dataset is not a raster";
    return false;
  }

  if (inspection)
  {
    if (band_index < 1 || band_index > dataset->GetRasterCount())
    {
      last_error = "Requested raster band is outside the available band range";
      return false;
    }

    double cells = static_cast<double>(nXsize) * nYsize;
    bool finite_transform = true;
    for (double value : geo_transform)
      finite_transform = finite_transform && std::isfinite(value);

    double right = geo_transform[0] + nXsize * geo_transform[1];
    double bottom = geo_transform[3] + nYsize * geo_transform[5];
    if (nXsize <= 0 || nYsize <= 0 || cells > std::numeric_limits<int>::max() ||
        !finite_transform || geo_transform[1] <= 0 || geo_transform[5] >= 0 ||
        !std::isfinite(right) || !std::isfinite(bottom))
    {
      last_error = "Raster metadata has invalid bounds, resolution, or grid dimensions";
      return false;
    }
  }

  // Multiple band reading not supported yet
  nBands = 1;

  // Compute Grid members
  ncols = nXsize;
  nrows = nYsize;
  ncells = inspection ? ncols*nrows : ncols*nrows*ncells;
  xres = geo_transform[1];
  yres = geo_transform[5]*-1;
  xmin = geo_transform[0];
  ymax = geo_transform[3];
  xmax = xmin + nXsize * geo_transform[1];
  ymin = ymax + nYsize * geo_transform[5];

  // Compute Raster members
  extent[0] = xmin;
  extent[1] = ymin;
  extent[2] = xmax;
  extent[3] = ymax;

  return true;
}

float Raster::get_value(double x, double y, int layer) const
{
  int cell = cell_from_xy(x,y);
  return get_value(cell, layer);
}

float Raster::get_value(int cell, int layer) const
{
  if (cell < ncells && cell >= 0)
    return data[cell + (layer-1)*ncells];
  else
    return nodata;
}

float Raster::get_value_bilinear(double x, double y, int layer) const
{
  // Get the column and row indices
  int cell = cell_from_xy(x, y);
  int col = col_from_cell(cell);
  int row = row_from_cell(cell);

  if (cell== -1) return nodata;

  auto neighbours = four_local_neighbours(x, y);
  int pos = neighbours[4]; // The 5th element tells us in which of the four the points belong

  // Get the values of the four corner cells
  float v11 = get_value(neighbours[0], layer);
  float v12 = get_value(neighbours[1], layer);
  float v21 = get_value(neighbours[2], layer);
  float v22 = get_value(neighbours[3], layer);

  // Check for NAs
  bool n1 = is_na(v11);
  bool n2 = is_na(v12);
  bool n3 = is_na(v21);
  bool n4 = is_na(v22);

  // Initialize weights and interpolated value
  double weight_sum = 0.0;
  double v_interpolated = 0.0;

  // Compute fractional distances from the pixel where the point belong
  double x_cell_center = x_from_col(col);
  double y_cell_center = y_from_row(row);
  double x_frac = std::abs(x - x_cell_center) / xres;
  double y_frac = std::abs(y_cell_center - y) / yres;

  // The reference is  the pixel(2,1) (neighbors[2]). See https://seadas.gsfc.nasa.gov/help-8.1.0/general/overview/ResamplingMethods.html
  // thus our reference if not correct. Invert the fraction.
  if (pos == 0)      { }
  else if (pos == 1) { x_frac = 1-x_frac; }
  else if (pos == 2) { y_frac = 1-y_frac; }
  else if (pos == 3) { x_frac = 1-x_frac; y_frac = 1-y_frac; }

  // Accumulate contributions from valid neighbors
  if (!n1)
  {
    double w = (1 - x_frac) * (1 - y_frac);
    v_interpolated += v11 * w;
    weight_sum += w;
  }
  if (!n2)
  {
    double w = x_frac * (1 - y_frac);
    v_interpolated += v12 * w;
    weight_sum += w;
  }
  if (!n3)
  {
    double w = (1 - x_frac) * y_frac;
    v_interpolated += v21 * w;
    weight_sum += w;
  }
  if (!n4)
  {
    double w = x_frac * y_frac;
    v_interpolated += v22 * w;
    weight_sum += w;
  }

  // Normalize if weights exist
  if (weight_sum > 0.0)
  {
    v_interpolated /= weight_sum;
    return static_cast<float>(v_interpolated);
  }

  // Return nodata if all neighbors are invalid
  return nodata;
}

void Raster::set_value(double x, double y, float value, int layer)
{
  int cell = cell_from_xy(x,y);
  set_value(cell, value, layer);
}

void Raster::set_value(int cell, float value, int layer)
{
  if (data.size() == 0)
  {
    data.resize(nBands*ncells);
    std::fill(data.begin(), data.end(), nodata);
  }

  if (cell < ncells && cell >= 0)
    data[cell + (layer-1)*ncells] = value;
}

bool Raster::set_nbands(int nbands)
{
  if (!GDALdataset::set_nbands(nbands))
  {
    return false; // # nocov
  }

  if (data.size() > 0)
  {
    data.resize(nBands*ncells);
  }

  return true;
}

bool Raster::copy_data(const Raster& other)
{
 if (ncells != other.ncells || nBands != other. nBands)
 {
   last_error = "Internal error: incompatible raster for copy. Please report.";
   return false;
 }

  data.resize(ncells*nBands);
  std::copy(other.data.begin(), other.data.end(), data.begin());
  return true;
}

void Raster::set_chunk(const Chunk& chunk)
{
  buffer = std::ceil(chunk.buffer/xres); // buffer in pixel
  circular = chunk.shape == ShapeType::CIRCLE;
  aoi = chunk.aoi;

  // A circular chunk that a move made something else than a circle (a reprojection, a matrix that
  // is not a similarity) is no longer circular: it comes as a rectangle with the outline of its
  // circle, which write() masks the raster with (Chunk::start_move())
  footprint = nullptr;
  if (!chunk.footprint.coordinates.empty())
  {
    PolygonShape* outline = new PolygonShape();
    outline->add_ring(chunk.footprint);
    outline->build();
    footprint.reset(outline);
  }

  //print("Chunk %.1lf %.1lf %.1lf %.1lf (+%.1lf m)\n", chunk.xmin, chunk.xmax, chunk.ymin, chunk.ymax, chunk.buffer);

  // Adjust the grid to the chunk
  xmin = ROUNDANY(chunk.xmin - 0.5 * xres, xres) ;
  ymin = ROUNDANY(chunk.ymin - 0.5 * xres, xres) ;
  xmax = ROUNDANY(chunk.xmax - 0.5 * xres, xres) + xres;
  ymax = ROUNDANY(chunk.ymax - 0.5 * yres, yres) + yres;

  // Keep the existing pixel-aligned circular mask, located in the original
  // query rather than centred on a grid cropped to the available data: the
  // chunk bounds the grid is built from are clamped to the extent of the
  // files, the requested circle is the one query_bounds() returns. The mask
  // is the grid the requested circle would have, counted in whole pixels from
  // the corner of the actual grid so that the test in write() is exact.
  if (circular)
  {
    double qxmin, qymin, qxmax, qymax;
    chunk.query_bounds(qxmin, qymin, qxmax, qymax);
    double query_xmin = ROUNDANY(qxmin - 0.5 * xres, xres);
    double query_ymin = ROUNDANY(qymin - 0.5 * yres, yres);
    double query_xmax = ROUNDANY(qxmax - 0.5 * xres, xres) + xres;
    double query_ymax = ROUNDANY(qymax - 0.5 * yres, yres) + yres;
    circle_hwidth = std::round((query_xmax - query_xmin) / xres) / 2;
    circle_center_col = std::round((query_xmin - xmin) / xres) + circle_hwidth;
    circle_center_row = std::round((ymax - query_ymax) / yres) + std::round((query_ymax - query_ymin) / yres) / 2;
  }

  //print("Raster %.1lf %.1lf %.1lf %.1lf (+%d pix)\n", xmin, xmax, ymin, ymax, buffer);

  // Add a buffer
  xmin -= buffer*xres;
  ymin -= buffer*xres;
  xmax += buffer*xres;
  ymax += buffer*xres;

  //print("Raster %.1lf %.1lf %.1lf %.1lf (+%d pix)\n\n", xmin, xmax, ymin, ymax, buffer);

  ncols = std::round((xmax-xmin)/xres);
  nrows = std::round((ymax-ymin)/yres);
  ncells = ncols*nrows;

  data.clear();
  data.resize(nBands*ncells);
  std::fill(data.begin(), data.end(), nodata);
}

bool Raster::focal(float size, float (*operation)(std::vector<float>&))
{
  int psize = std::ceil(size/xres); // pixel size of the windows

  float square_radius = std::pow(size/2.0, 2);
  if (square_radius < xres/2) square_radius = std::pow(xres/2, 2);

  // The new vector of data
  std::vector<float> ans(data.size(), nodata);

  // Temporary vector allocated to store raster values of the current windows
  std::vector<float> vals;
  vals.reserve(128);

  // Apply the focal on all the bands
  for (int band = 1; band <= nBands; band++)
  {
    for (int cell = 0; cell < ncells; cell++)
    {
      float center_val = get_value(cell, band);
      int center_row = row_from_cell(cell);
      int center_col = col_from_cell(cell);

      for (int row = std::max(0, center_row - psize); row < std::min(nrows, center_row + psize); row++)
      {
        for (int col = std::max(0, center_col - psize); col < std::min(ncols, center_col + psize); col++)
        {
          float val = (*this)(row, col, band);
          if (val == nodata) continue;

          // Circular windows
          float square_dist = std::pow((row - center_row)*yres, 2) + std::pow((col - center_col)*xres, 2);
          if (square_dist <= square_radius)
            vals.push_back(val);
        }
      }

      if (!vals.empty())
      {
        ans[(band - 1) * ncells + cell] = operation(vals);
      }

      vals.clear();
    }
  }

  std::swap(data, ans);

  return true;
}

bool Raster::get_chunk(const Chunk& chunk, int band_index)
{
  if (!dataset)
  {
    last_error = "Internal error: cannot get a raster chunk from uninitialized GDALDataset"; // # nocov
    return false; // # nocov
  }

  if (dataset->GetRasterCount() < band_index)
  {
    last_error = "Cannot read this band that is beyond the number of bands of this dataset";
    return false;
  }

  // Compute the size and number of cells of this chunk. Initialize the grid for this chunk.
  //double extended = buffer*xres; // buffer is given in pixel for a raster
  set_chunk(chunk);

  /*
   The query may be outside the actual raster on disk for two reasons:
    1. A buffer: is requested but we are on the edges of the raster.
    2. User error: and the point cloud is larger than the raster leading to a query outside the raster
       GDAL does not support querying a chunk that does not fit the underlying data. But in lasR
       we MUST NOT fail. Instead, everything that is beyond the raster must be loaded with NAs
   */
  double minx = this->xmin;
  double miny = this->ymin;
  double maxx = this->xmax;
  double maxy = this->ymax;
  if (minx < extent[0]) minx = extent[0];
  if (miny < extent[1]) miny = extent[1];
  if (maxx > extent[2]) maxx = extent[2];
  if (maxy > extent[3]) maxy = extent[3];
  int ncols = std::round((maxx-minx)/xres);
  int nrows = std::round((maxy-miny)/yres);
  int ncells = ncols*nrows;

  // Read raster data
  GDALRasterBand *band = dataset->GetRasterBand(band_index);
  eType = band->GetRasterDataType();
  nodata = band->GetNoDataValue();

  // We usually work only with a chunk. We need to compute the xy offsets considering that
  // we only have partial data in memory
  int xoffset = floor_snapped((minx - geo_transform[0]) / geo_transform[1]);
  int yoffset = floor_snapped((maxy - geo_transform[3]) / geo_transform[5]);

  // Read raster data
  void* gdal_buffer = CPLMalloc(ncells*sizeof(float));
  CPLErr err = band->RasterIO(GF_Read, xoffset, yoffset, ncols, nrows, gdal_buffer, ncols, nrows, GDT_Float32, 0, 0);
  if (err != CE_None)
  {
    last_error = std::string(CPLGetLastErrorMsg()); // # nocov
    return false; // # nocov
  }

  // This is the grid corresponding the data actually read
  Grid gdal_grid(minx, miny, maxx, maxy, nrows, ncols);

  // Allocate memory for the actual raster data with potentially more cells than what was actually read
  data.resize(this->ncells);
  std::fill(data.begin(), data.end(), nodata);

  // Copy the data read from the raster to the actual chunk by celll
  for (int i = 0 ; i < ncols*nrows ; i++)
  {
    double x = gdal_grid.x_from_cell(i);
    double y = gdal_grid.y_from_cell(i);
    int cell = cell_from_xy(x,y);
    if (cell != -1) data[cell] = ((float*)gdal_buffer)[i];
  }

  CPLFree(gdal_buffer);

  return true;
}

bool Raster::write()
{
  if (data.size() == 0)
  {
    last_error = "cannot write with uninitialized data"; // # nocov
    return false; // # nocov
  }

  if (!dataset)
  {
    last_error = "cannot write with uninitialized GDALDataset"; // # nocov
    return false; // # nocov
  }

  // We usually work only with a chunk. We need to compute the xy offsets considering that
  // we only have partial data in memory
  int xoffset = floor_snapped((xmin + buffer*xres - geo_transform[0]) / geo_transform[1]);
  int yoffset = floor_snapped((ymax - buffer*yres - geo_transform[3]) / geo_transform[5]);

  // Write the data to the raster band. If the raster is buffered we only write the main data
  // without the buffer
  CPLErr err;

  // The area-of-interest mask does not depend on the band, so it is built once here instead of
  // once per band inside the loop below
  int ncols_no_buffer = ncols - 2*buffer;
  int nrows_no_buffer = nrows - 2*buffer;
  std::vector<bool> aoi_mask;
  if (buffer != 0 && aoi != nullptr)
  {
    aoi_mask.resize((size_t)ncols_no_buffer*nrows_no_buffer);
    for (int row = buffer ; row < nrows - buffer ; ++row)
    {
      for (int col = buffer ; col < ncols - buffer ; ++col)
      {
        size_t idx = (size_t)(row-buffer)*ncols_no_buffer + (col-buffer);
        aoi_mask[idx] = aoi->contains(x_from_col(col), y_from_row(row));
      }
    }
  }

  // Likewise for the outline of a circular chunk that a move made something else than a circle: a
  // cell is kept if its centre lies inside. The centre of the cell is not rounded like x_from_col()
  // rounds it: a ten-thousandth of a degree is several metres
  std::vector<bool> footprint_mask;
  if (buffer != 0 && footprint != nullptr)
  {
    footprint_mask.resize((size_t)ncols_no_buffer*nrows_no_buffer);
    for (int row = buffer ; row < nrows - buffer ; ++row)
    {
      for (int col = buffer ; col < ncols - buffer ; ++col)
      {
        size_t idx = (size_t)(row-buffer)*ncols_no_buffer + (col-buffer);
        footprint_mask[idx] = footprint->contains(xmin + (col+0.5)*xres, ymax - (row+0.5)*yres);
      }
    }
  }

  for (auto i = 1 ; i <= nBands ; ++i)
  {
    if (buffer == 0)
    {
      err = dataset->GetRasterBand(i)->RasterIO(GF_Write, xoffset, yoffset, ncols, nrows, &data[(i-1)*ncells], ncols, nrows, eType, 0, 0);
    }
    else
    {
      //printf("There is a buffer of size %d that need to be removed in the raster\n", buffer);
      std::vector<float> data_no_buffer(ncols_no_buffer*nrows_no_buffer);
      std::fill(data_no_buffer.begin(), data_no_buffer.end(), nodata);
      for (int row = buffer ; row < nrows - buffer ; ++row)
      {
        for (int col = buffer ; col < ncols - buffer ; ++col)
        {
          int originalIndex = row * ncols + col + (i-1)*ncells;

          int new_row = (row - buffer);
          int new_col = (col - buffer);
          int modifiedIndex = new_row * ncols_no_buffer + new_col;

          float val = data[originalIndex];

          // Remove the buffer but the query is circular
          if (circular)
          {
            double dx = new_col - circle_center_col;
            double dy = new_row - circle_center_row;
            if (dx*dx + dy*dy > circle_hwidth*circle_hwidth) val = NA_F32_RASTER;
          }

          // Stripping the buffer only cuts a rectangular frame. The pixels the buffer points fed
          // outside the area of interest are still there and must be discarded as well
          if (aoi != nullptr && !aoi_mask[(size_t)new_row*ncols_no_buffer + new_col]) val = NA_F32_RASTER;

          // The same goes for the pixels outside a circle that a move made something else: the test
          // above on the shape is for a circle that still is one
          if (footprint != nullptr && !footprint_mask[(size_t)new_row*ncols_no_buffer + new_col]) val = NA_F32_RASTER;

          data_no_buffer[modifiedIndex] = val;
        }
      }

      err = dataset->GetRasterBand(i)->RasterIO(GF_Write, xoffset, yoffset, ncols_no_buffer, nrows_no_buffer, &data_no_buffer[0], ncols_no_buffer, nrows_no_buffer, eType, 0, 0);
    }

    // Handle errors
    if (err != CE_None)
    {
      last_error = std::string(CPLGetLastErrorMsg()); // # nocov
      return false; // # nocov
    }
  }

  return true;
}

// # nocov start
void Raster::show() const
{
  print("class     : Raster\n");
  print("dimension : %d %d %d\n", nXsize, nYsize, nBands);
  print("chunk     : %d %d\n", ncols, nrows);
  print("resolution: %.2lf %.2lf\n", xres, yres);
  print("extent    : %.2lf %.2lf %.2lf %.2lf\n", xmin, ymin, xmax, ymax);
  print("filename  : %s\n", file.c_str());
  print("data init : %s\n", (data.size() == 0) ? "false" : "true");
}
// # nocov end
