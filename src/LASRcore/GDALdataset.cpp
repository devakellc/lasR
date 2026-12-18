#include "GDALdataset.h"
#include "NA.h"

#if defined(__linux__) && GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3,12,0)
#include <linux/magic.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <cpl_string.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace {
bool is_nfs(const std::string& directory)
{
  struct statfs fs;
  if (statfs(directory.empty() ? "." : directory.c_str(), &fs) != 0) return false;
  return fs.f_type == NFS_SUPER_MAGIC;
}

class PrivateTempDir
{
public:
  PrivateTempDir()
  {
    const char* configured = CPLGetConfigOption(temp_dir_option, nullptr);
    if (configured == nullptr) configured = CPLGetConfigOption("TMPDIR", nullptr);
    if (configured == nullptr) configured = CPLGetConfigOption("TEMP", nullptr);
    if (configured == nullptr) configured = "/tmp";

    // Staging on NFS would defeat the purpose: require a local directory for the private temp dir.
    std::string base = configured;
    if (base.empty() || is_nfs(base)) return;

    std::string pattern = base;
    if (pattern.back() != '/') pattern += '/';
    pattern += "lasr-geopackage-XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    if (char* created = mkdtemp(name.data())) path = created;
  }

  ~PrivateTempDir()
  {
    if (!path.empty()) rmdir(path.c_str());
  }

  std::string path;

private:
  static constexpr const char* temp_dir_option = "CPL_TMPDIR";
};

const std::string& private_temp_dir()
{
  static const PrivateTempDir dir;
  return dir.path;
}

class LocalGeoPackage
{
public:
  LocalGeoPackage(const std::string& file, bool geopackage)
  {
    if (!geopackage) return;

    // GDAL stages local files only for FORCED, so treat only an explicit false as an opt-out.
    const char* configured = CPLGetConfigOption(write_option, nullptr);
    if (configured != nullptr && !CPLTestBool(configured)) return;

    const std::string directory = CPLGetPathSafe(file.c_str());
    if (!is_nfs(directory)) return;

    const std::string& temp = private_temp_dir();
    if (temp.empty()) return;

    // Keep SQLite transactions in a private local directory and let GDAL copy the closed file to NFS.
    staged = true;
    CPLSetThreadLocalConfigOption(write_option, "FORCED");
    CPLSetThreadLocalConfigOption(temp_dir_option, temp.c_str());
  }

  ~LocalGeoPackage()
  {
    if (staged)
    {
      CPLSetThreadLocalConfigOption(temp_dir_option, nullptr);
      CPLSetThreadLocalConfigOption(write_option, nullptr);
    }
  }

private:
  static constexpr const char* write_option = "CPL_VSIL_USE_TEMP_FILE_FOR_RANDOM_WRITE";
  static constexpr const char* temp_dir_option = "CPL_TMPDIR";
  bool staged = false;
};
}
#endif

bool GDALdataset::initialized = false;

GDALdataset::GDALdataset()
{
  nBands = 0;
  nXsize = 0;
  nYsize = 0;
  geo_transform[0] = 0;
  geo_transform[1] = 0;
  geo_transform[2] = 0;
  geo_transform[3] = 0;
  geo_transform[4] = 0;
  geo_transform[5] = 0;

  dataset = nullptr;
  layer = nullptr;

  last_error_code = -1;

  nodata = NA_F32_RASTER;
  eGType = wkbUnknown;
  eType = GDT_Float32;
  dType = GDALDatasetType::UNDEFINED;
}

/*GDALdataset::GDALdataset(const GDALdataset& other)
{
  nBands = other.nBands;
  nXsize = other.nXsize;
  nYsize = other.nYsize;
  memcpy(geo_transform, other.geo_transform, 6*sizeof(double));

  dataset = nullptr;
  layer = nullptr;

  nodata = other.nodata;
  eGType = other.eGType;
  eType = other.eType;
  dType = other.dType;

  band_names = other.band_names;

  oSRS = other.oSRS;
}*/

bool GDALdataset::set_raster(double xmin, double ymax, int ncols, int nrows, double res)
{
  if (!check_dataset_is_not_initialized())
  {
    return false; // # nocov
  }

  geo_transform[0] = xmin;
  geo_transform[1] = res;
  geo_transform[2] = 0;
  geo_transform[3] = ymax;
  geo_transform[4] = 0;
  geo_transform[5] = -res;
  nXsize = ncols;
  nYsize = nrows;
  nBands = 1;
  eGType = wkbUnknown;
  band_names.resize(1);
  dType = GDALDatasetType::RASTER;

  return true;
}

bool GDALdataset::set_vector(OGRwkbGeometryType geometry_type)
{
  if (!check_dataset_is_not_initialized())
  {
    return false; // # nocov
  }

  nBands = 0;
  nXsize = 0;
  nYsize = 0;
  eGType = geometry_type;
  band_names.clear();
  dType = GDALDatasetType::VECTOR;

  return true;
}

bool GDALdataset::set_geometry_type(OGRwkbGeometryType geometry_type)
{
  if (!check_dataset_is_not_initialized())
  {
    return false; // # nocov
  }

  eGType = geometry_type;
  return true;
}

bool GDALdataset::set_nbands(int nbands)
{
  if (!check_dataset_is_not_initialized() && !check_dataset_is_raster())
  {
    return false; // # nocov
  }

  nBands = nbands;
  band_names.resize(nBands);
  return true;
}

bool GDALdataset::create_file()
{
  if (!check_dataset_is_not_initialized())
  {
    return false; // # nocov
  }

  if (file.empty())
  {
    last_error = "No filename"; // # nocov
    return false; // # nocov
  }

  if (dType == GDALDatasetType::UNDEFINED)
  {
    last_error = "GDALdataset must be either of type raster of vector"; // # nocov
    return false; // # nocov
  }

  initialize_gdal();

  GDALDriver* driver = nullptr;

  // Extract the driver name from the filename's extension
  size_t dotpos = file.find_last_of(".");
  if (dotpos == std::string::npos)
  {
    char buffer[1024];
    snprintf(buffer, sizeof(buffer), "cannot find file extension for '%s'", file.c_str());
    last_error = std::string(buffer);
    return false;
  }

  std::string ext = file.substr(dotpos + 1);
  const auto it = extension2driver.find(ext);
  if (it == extension2driver.end())
  {
    char buffer[64];
    snprintf(buffer, sizeof(buffer), "file extension '%s' not registered in the database", ext.c_str());
    last_error = std::string(buffer);
    return false;
  }

  driver = GetGDALDriverManager()->GetDriverByName(it->second.c_str());

  if (!driver)
  {
    // # nocov start
    char buffer[64];
    snprintf(buffer, sizeof(buffer),  "no suitable GDAL driver found with name '%s'.", it->second.c_str());
    last_error = std::string(buffer);
    return false;
    // # nocov end
  }

  const char* isRaster = driver->GetMetadataItem(GDAL_DCAP_RASTER);
  const char* isVector = driver->GetMetadataItem(GDAL_DCAP_VECTOR);

  switch (dType)
  {
  case RASTER:
    if (!isRaster || std::string(isRaster) != "YES")
    {
      last_error = "Expecting a raster format for: " + file;
      return false;
    }
    break;

  case VECTOR:
    if (!isVector || std::string(isVector) != "YES")
    {
      last_error = "Expecting a vector format for: " + file;
      return false;
    }
    break;

  case UNDEFINED:
    last_error = "GDAL dataset type undefined. Please report.";
    return false;
    break;
  }

  // Writing options (compression and co)
  char** papszOptions = NULL;
  if (strcmp(driver->GetDescription(), "GTiff") == 0)
  {
    papszOptions = CSLSetNameValue(papszOptions, "COMPRESS", "ZSTD");
    papszOptions = CSLSetNameValue(papszOptions, "PREDICTOR", "3");
    papszOptions = CSLSetNameValue(papszOptions, "ZSTD_LEVEL", "9");
    papszOptions = CSLSetNameValue(papszOptions, "TILED", "YES");
    papszOptions = CSLSetNameValue(papszOptions, "BIGTIFF", "IF_SAFER");
  }

  {
#if defined(__linux__) && GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3,12,0)
    LocalGeoPackage local_geopackage(file, ext == "gpkg");
#endif
    dataset.reset(driver->Create(file.c_str(), nXsize, nYsize, nBands, eType, papszOptions), GDALClose);
  }

  if (!dataset)
  {
    // # nocov start
    char buffer[512];
    snprintf(buffer, sizeof(buffer), "error %d while creating GDAL dataset. %s", CPLGetLastErrorNo(),  CPLGetLastErrorMsg());
    last_error = std::string(buffer);
    return false;
    // # nocov end
  }

  if (is_raster())
  {
    dataset->SetSpatialRef(&oSRS);
    dataset->SetGeoTransform(geo_transform);

    for (int i = 1 ; i <= nBands ; ++i)
    {
      dataset->GetRasterBand(i)->SetNoDataValue(nodata);
      dataset->GetRasterBand(i)->SetDescription(band_names[i-1].c_str());
    }
  }
  else
  {
    if (eGType == wkbUnknown)
    {
      last_error = "no geometry type recorded for this GDALdataset"; // # nocov
      return false; // # nocov
    }

    layer = dataset->CreateLayer("layer", &oSRS, eGType, nullptr);

    if (layer == nullptr)
    {
      // # nocov start
      char buffer[512];
      snprintf(buffer, sizeof(buffer), "error %d while creating GDAL dataset layer. %s", CPLGetLastErrorNo(),  CPLGetLastErrorMsg());
      last_error = std::string(buffer);
      return false;
      // # nocov end
    }
  }

  return true;
}

bool GDALdataset::read_file()
{
  if (!check_dataset_is_not_initialized())
  {
    return false; // # nocov
  }

  initialize_gdal();

  // Open the raster dataset
  dataset.reset((GDALDataset*)GDALOpen(file.c_str(), GA_ReadOnly));
  if (dataset == nullptr)
  {
    last_error = "Error: Unable to open raster dataset.";
    return false;
  }

  // Get CRS information
  const char *wkt = dataset->GetProjectionRef();
  if (wkt != nullptr && strlen(wkt) > 0)
  {
    oSRS.importFromWkt(wkt);
  }

  // Check if the dataset if a raster or a vector
  nBands = dataset->GetRasterCount();
  if (nBands == 0)
  {
    last_error = "Only raster are supported in read mode";
    return false;
  }
  else
  {
    // Get raster information
    nXsize = dataset->GetRasterXSize();
    nYsize = dataset->GetRasterYSize();
    nBands = dataset->GetRasterCount();

    // Get geotransform information
    dataset->GetGeoTransform(geo_transform);

    dType = GDALDatasetType::RASTER;
  }

  return true;
}

// Flushes the dataset and closes it if nothing else holds it, and tells if GDAL could finish the
// file. GDAL goes on writing after the last write call returned: the last tiles and the directory
// of a GeoTIFF, the commit of a GeoPackage, are written when the dataset is flushed and closed.
// The shared_ptr deleter calls GDALClose() and drops its result, so a disk that filled up there
// went unnoticed.
bool GDALdataset::close()
{
  if (!dataset) return true;

  layer = nullptr; // owned by the dataset

  // FlushCache() and Close() return an error from GDAL 3.7 only. The error state is per thread
  // and is set by every failure whatever the version
  bool ok = true;
  std::string reason;
  auto check = [&ok, &reason](bool success)
  {
    CPLErr type = CPLGetLastErrorType();
    if (success && type != CE_Failure && type != CE_Fatal) return;
    if (ok) reason = CPLGetLastErrorMsg();
    ok = false;
  };

  CPLErrorReset();

#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3,7,0)
  check(dataset->FlushCache(false) == CE_None);
#else
  dataset->FlushCache();
  check(true);
#endif

  // A dataset shared with the other clones of the stage (one file for all the chunks) stays open
  // for them: the last one to let go closes it
  if (dataset.use_count() == 1)
  {
    CPLErrorReset();
#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3,7,0)
    check(dataset->Close() == CE_None);
#endif
    dataset.reset();
    check(true);
  }
  else
  {
    dataset.reset();
  }

  if (!ok)
  {
    last_error = "GDAL failed to finish writing '" + file + "'";
    if (!reason.empty()) last_error += ": " + reason;
  }

  return ok;
}

bool GDALdataset::set_band_name(std::string name, int band)
{
  if (!check_dataset_is_raster())
  {
    return false; // # nocov
  }

  if (band >= nBands || band < 0)
  {
    last_error = "Invalid band number"; // # nocov
    return false; // # nocov
  }

  band_names[band] = name;

  if (dataset)
  {
    dataset->GetRasterBand(band+1)->SetDescription(band_names[band].c_str());
  }

  return true;
}

bool GDALdataset::set_crs(const CRS& crs)
{
  oSRS = crs.get_crs();
  return true;
}

bool GDALdataset::check_dataset_is_not_initialized()
{
  if (dataset)
  {
    last_error = "Cannot perform the operation: the GDAL dataset is already initialized.";
    return false;
  }

  return true;
}

bool GDALdataset::check_dataset_is_raster()
{
  if (!is_raster())
  {
    last_error =  "Cannot perform the operation: the GDAL dataset is is not a raster";
    return false;
  }

  return true;
}

void GDALdataset::initialize_gdal()
{
  if (!initialized)
  {
    GDALAllRegister(); // Register GDAL drivers
    initialized = true; // Mark initialization as complete
  }
}

const std::map<std::string, std::string> GDALdataset::extension2driver = {
  {"bna", "BNA"}, // Vector
  {"csv", "CSV"},
  {"e00", "AVCE00"},
  {"fgb", "FlatGeobuf"},
  {"gdb", "OpenFileGDB"},
  {"geojson", "GeoJSON"},
  {"gml", "GML"},
  {"gmt", "GMT"},
  {"gpkg", "GPKG"},
  {"gps", "GPSBabel"},
  {"gpx", "GPX"},
  {"gtm", "GPSTrackMaker"},
  {"gxt", "Geoconcept"},
  {"jml", "JML"},
  {"kml", "KML"},
  {"map", "WAsP"},
  {"mdb", "Geomedia"},
  {"nc", "netCDF"},
  {"ods", "ODS"},
  {"osm", "OSM"},
  {"pbf", "OSM"},
  {"shp", "ESRI Shapefile"},
  {"sqlite", "SQLite"},
  {"vdv", "VDV"},
  {"xls", "xls"},
  {"xlsx", "XLSX"},
  {"tif", "GTiff"}, // Raster
  {"tiff", "GTiff"},
  {"jpg", "JPEG"},
  {"jpeg", "JPEG"},
  {"png", "PNG"},
  {"gif", "GIF"},
  {"bmp", "BMP"},
  {"jp2", "JPEG2000"},
  {"ecw", "ECW"},
  {"sid", "MrSID"},
  {"kml", "KML"},
  {"kmz", "KMZ"},
  {"gdb", "OpenFileGDB"},
  {"vrt", "VRT"},
  {"dxf", "DXF"}
};