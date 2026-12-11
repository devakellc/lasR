#include "writelas.h"

#include "LASio.h"

#include <algorithm>  // std::equal
#include <cctype>
#include <cmath>      // std::isfinite
#include <exception>  // std::exception

namespace
{
  bool path_has_copc_suffix(const std::string& path)
  {
    static const std::string suffix = ".copc.laz";
    if (path.size() < suffix.size()) return false;
    return std::equal(suffix.rbegin(), suffix.rend(), path.rbegin(),
                      [](char a, char b) {
                        return std::tolower((unsigned char)a) ==
                               std::tolower((unsigned char)b);
                      });
  }

  // What the first chunk says of one axis of a merged output, added to the range [lo, hi] known
  // from the collection. A chunk that lies entirely elsewhere means a stage moved the points away
  // from that range, which then says nothing of the points: the chunk's range replaces it.
  void include_range(double& lo, double& hi, double chunk_lo, double chunk_hi)
  {
    if (!std::isfinite(chunk_lo) || !std::isfinite(chunk_hi) || chunk_lo > chunk_hi) return;

    if (chunk_hi < lo || chunk_lo > hi)
    {
      lo = chunk_lo;
      hi = chunk_hi;
    }
    else
    {
      lo = std::min(lo, chunk_lo);
      hi = std::max(hi, chunk_hi);
    }
  }
}

LASRlaswriter::LASRlaswriter()
{
  keep_buffer = false;
  keep_all = false;
  lasio = nullptr;
  copc_bbox_set = false;
  copc_bbox_xmin = copc_bbox_ymin = copc_bbox_zmin = 0.0;
  copc_bbox_xmax = copc_bbox_ymax = copc_bbox_zmax = 0.0;
  catalog_xmin = catalog_ymin = catalog_zmin = 0.0;
  catalog_xmax = catalog_ymax = catalog_zmax = 0.0;
  catalog_total_points = 0;
  catalog_bbox_valid = false;
  pipeline_xmin = pipeline_ymin = pipeline_xmax = pipeline_ymax = 0.0;
  pipeline_extent_valid = false;
}

bool LASRlaswriter::process(FileCollection*& ctg)
{
  // Capture the union bbox and total point count over all input files.
  // Used by set_header() to (a) size the COPC output's octree to the
  // union bbox, and (b) pick a non-trivial auto max_depth — the per-tile
  // header count alone is file-1's only and too small for multi-file
  // merges (compute_max_depth divides by max_points_per_octant and would
  // otherwise pick a too-shallow depth).
  if (ctg)
  {
    catalog_xmin = ctg->get_xmin();
    catalog_ymin = ctg->get_ymin();
    catalog_zmin = ctg->get_zmin();
    catalog_xmax = ctg->get_xmax();
    catalog_ymax = ctg->get_ymax();
    catalog_zmax = ctg->get_zmax();
    catalog_total_points = ctg->get_total_points();
    catalog_bbox_valid = (catalog_xmin <= catalog_xmax) &&
                         (catalog_ymin <= catalog_ymax) &&
                         (catalog_zmin <= catalog_zmax);
  }

  // The extent the parser handed to this stage: the catalog's, narrowed to the queries and the
  // area of interest, then moved by the stages that move the points (transform_crs,
  // transform_with with a matrix). Captured here because set_chunk() overwrites it per chunk.
  pipeline_xmin = xmin;
  pipeline_ymin = ymin;
  pipeline_xmax = xmax;
  pipeline_ymax = ymax;
  pipeline_extent_valid = std::isfinite(xmin) && std::isfinite(ymin) &&
                          std::isfinite(xmax) && std::isfinite(ymax) &&
                          xmin <= xmax && ymin <= ymax;
  return true;
}

LASRlaswriter::~LASRlaswriter() noexcept
{
  // Destructors must not throw: during stack unwinding from another exception
  // std::terminate would be called. lasio->close() swallows what finish()
  // throws when the COPC writer's finalize fails; the guard stays in case it
  // ever lets one through. The COPC writer unlinks a partial output itself.
  if (lasio)
  {
    // # nocov start
    warning("internal error: please report, a LASwriter is still opened when destructing LASRlaswriter. The LAS or LAZ file written may be corrupted\n");
    try
    {
      lasio->close();
    }
    catch (const std::exception& e)
    {
      warning("error during writer close in destructor (suppressed): %s\n", e.what());
    }
    catch (...)
    {
      warning("unknown error during writer close in destructor (suppressed)\n");
    }
    delete lasio;
    lasio = nullptr;
    // # nocov end
  }
}

bool LASRlaswriter::set_parameters(const nlohmann::json& stage)
{
  keep_buffer = stage.value("keep_buffer", false);
  experimental_writer = stage.value("experimental_writer", false);
  // JSON-default fallback matches the surface defaults (R/Python/api.h),
  // which depend on the writer: 128 = "normal" for the experimental writer,
  // 256 = "dense" for the legacy LASlib writer (per the api::write_copc
  // translation table). experimental_writer must be read first. Hand-written
  // JSON configs without this key, and write_las(), which never sets it, get
  // the same default that the language wrappers do.
  copc_density = stage.value("density", experimental_writer ? 128 : 256);
  copc_depth = stage.value("max_depth", -1);
  // JSON-default fallback if the key is missing matches the surface defaults
  // (R/Python/api.h). Hand-written JSON configs without this key get the
  // same single-level adaptive bumping that the language wrappers do.
  copc_max_extra_depth = stage.value("max_extra_depth", 1);
  copc_max_points_per_chunk = stage.value("max_points_per_chunk", -1);
  // Optional caller-provided bbox override for the COPC writer. JSON
  // shape: bbox = [xmin, ymin, zmin, xmax, ymax, zmax]. Only honoured
  // when experimental_writer = TRUE and the output is .copc.laz.
  // Validates that all 6 values are present and the box is non-degenerate.
  if (stage.contains("bbox") && stage["bbox"].is_array() && stage["bbox"].size() == 6)
  {
    const auto& b = stage["bbox"];
    copc_bbox_xmin = b[0].get<double>();
    copc_bbox_ymin = b[1].get<double>();
    copc_bbox_zmin = b[2].get<double>();
    copc_bbox_xmax = b[3].get<double>();
    copc_bbox_ymax = b[4].get<double>();
    copc_bbox_zmax = b[5].get<double>();
    // Reject non-finite values (NaN/Inf): the std::isless / > comparisons
    // below would not reliably reject them, and they'd propagate into
    // the octree geometry as garbage.
    if (!std::isfinite(copc_bbox_xmin) || !std::isfinite(copc_bbox_xmax) ||
        !std::isfinite(copc_bbox_ymin) || !std::isfinite(copc_bbox_ymax) ||
        !std::isfinite(copc_bbox_zmin) || !std::isfinite(copc_bbox_zmax))
    {
      last_error = "write_copc bbox: all 6 values must be finite (no NaN/Inf)";
      return false;
    }
    if (copc_bbox_xmin > copc_bbox_xmax ||
        copc_bbox_ymin > copc_bbox_ymax ||
        copc_bbox_zmin > copc_bbox_zmax)
    {
      last_error = "write_copc bbox: each min must be <= the corresponding max";
      return false;
    }
    copc_bbox_set = true;
  }
  version_minor = stage.value("version", 0xFF); // 0xFF auto-detect
  point_format = stage.value("pdrf", 0xFF);

  if (version_minor != 0xFF && version_minor > 4)
  {
    last_error = "Invalid version for LAS format";
    return false;
  }

  if (point_format != 0xFF && point_format > 10)
  {
    last_error = "Invalid point data format for LAS format";
    return false;
  }

  return true;
}


// The version and the point data format set_header() forces on the header it hands to
// LASio::init(), 0xFF for the ones the writer derives. The plan asks LASio::resolve_format()
// whether the attributes that reach this stage can be written with them
void LASRlaswriter::inspect(nlohmann::json& entry) const
{
  entry["las_format"] = {{"version", static_cast<int>(version_minor)}, {"pdrf", static_cast<int>(point_format)}};
}

bool LASRlaswriter::set_input_file_name(const std::string& file)
{
  ofile = template_filename;
  ifile = file;
  size_t pos = ofile.find('*');

  if (pos != std::string::npos)
  {
    ofile.replace(pos, 1, ifile);
  }

  return true;
}

bool LASRlaswriter::set_output_file(const std::string& file)
{
  template_filename = file;
  clean_copc_ext(template_filename);

  size_t pos = file.find('*');
  if (pos == std::string::npos)
  {
    merged = true;
  }

  return true;
}

bool LASRlaswriter::process(Point*& p)
{
  // In streaming mode the point is owned by reader_las. Desallocating it stops the pipeline
  if (p == nullptr) return true;
  if (p->get_deleted()) return true;

  // No writer initialized? Create a writer.
  if (!lasio->is_opened())
  {
    try
    {
      lasio->create(ofile);
      written.push_back(ofile);
    }
    catch (const std::exception& e)
    {
      last_error = e.what();
      return false;
    }
  }

  //  If the point in not in the buffer we can write it
  if (keep_all || !is_buffer_point(p))
  {
    if (!pointfilter.filter(p))
    {
      // If we write in a merged file the points may come from different file formats
      /*if (merged)
       {
       if (p->quantizer->x_offset != offsets[0] || p->quantizer->x_scale_factor != scales[0])
       {
       double coordinate = (p->get_x() - offsets[0])/scales[0];
       p->set_X(I32_QUANTIZE(coordinate));
       }

       if (p->quantizer->y_offset != offsets[1] || p->quantizer->y_scale_factor != scales[1])
       {
       double coordinate = (p->get_y() - offsets[1])/scales[1];
       p->set_Y(I32_QUANTIZE(coordinate));
       }

       if (p->quantizer->z_offset != offsets[2] || p->quantizer->z_scale_factor != scales[2])
       {
       double coordinate = (p->get_z() - offsets[2])/scales[2];
       p->set_Z(I32_QUANTIZE(coordinate));
       }
       }*/

      // lasio->write_point can throw — the COPC writer reports per-point
      // I/O failures as runtime_error. Catch and report via last_error so
      // the engine sees a normal stage failure instead of an uncaught
      // exception (the parallel executor's catch in execute.cpp only
      // handles std::string, so an exception here would terminate the
      // worker thread).
      try
      {
        if (!lasio->write_point(p)) return false;
      }
      catch (const std::exception& e)
      {
        last_error = e.what();
        return false;
      }
    }
  }

  return true;
}

bool LASRlaswriter::process(PointCloud*& las)
{
  progress->reset();
  progress->set_prefix("Write LAS");
  progress->set_total(las->npoints);

  Point* p;
  while (las->read_point())
  {
    p = &las->point;
    if (!process(p))
      return false; // # nocov

    (*progress)++;
    progress->show();
    if (progress->interrupted()) break;
  }

  progress->done();
  return true;
}

bool LASRlaswriter::set_header(Header*& header)
{
  // We are receiving a new header because a reader start reading a new file

  // If we still have an interface this means that we are merging multiple files
  // We don't need to create a new writer.
  if (lasio)
  {
    lasio->reset_accessor();
    return true;
  }

  // Use a tmp copy of the header to force some option without modifying the original header
  Header h = *header;
  h.signature = "LASF";
  h.point_data_format = point_format;
  h.version_minor = version_minor;

  // For multi-file merge into a single COPC output, override the per-tile
  // bbox AND the per-tile point count with the FileCollection's union and
  // total. The COPC writer uses these at open(): bbox sizes the octree,
  // total point count drives the auto-max_depth heuristic. Without the
  // count override, depth comes out from file 1's count alone and is
  // far too shallow for the merged data set (single-chunk pseudo-COPC).
  //
  // Gate on (merged && copc-suffix output): per-file mode (`*` placeholder)
  // creates one output per input tile, and each tile's output should use
  // its own bbox/count — applying the catalog values there would inflate
  // every per-tile output to cover the whole input set. Non-COPC writes
  // ignore both fields at open anyway, but skip the override for clarity.
  const bool merged_copc = merged && path_has_copc_suffix(template_filename);
  if (merged_copc && experimental_writer && !catalog_bbox_valid)
  {
    // Catalog bbox is invalid (typically: legacy 4D-only VPC where the
    // reader couldn't recover z bounds; or no FileCollection seen). With
    // a missing catalog bbox, set_header would silently fall back to
    // file-1's per-tile bbox/count — sizing the merged COPC's octree
    // and auto-depth from a single tile, which produces a structurally
    // bad output (clamping at close, too-shallow depth). Refuse loudly
    // so the user fixes the input rather than getting a quietly skewed
    // file. Only the new writer needs this guard: LASlib's
    // LASwriterCOPC inventories at close and doesn't depend on accurate
    // open-time bbox/count.
    last_error = "Cannot write merged COPC: input catalog has no valid 3D "
      "bounding box. This typically means the input is a legacy VPC whose "
      "proj:bbox is 4-element (no z). Either regenerate the VPC with a "
      "6-element properties.proj:bbox, or write per-tile COPC by using a "
      "'*' placeholder in the output filename.";
    return false;
  }
  if (catalog_bbox_valid && merged_copc)
  {
    h.min_x = catalog_xmin;
    h.min_y = catalog_ymin;
    h.min_z = catalog_zmin;
    h.max_x = catalog_xmax;
    h.max_y = catalog_ymax;
    h.max_z = catalog_zmax;
    h.number_of_point_records = catalog_total_points;

    // A stage upstream moved the points out of the catalog's bounding box (transform_crs,
    // transform_with with a matrix): the catalog's box is in the coordinates the files were
    // read in, and every point would fall outside the octree. Size it on the extent the stages
    // reported instead. Without a move that extent is the catalog's, or a part of it narrowed
    // to the queries, and the catalog's box is kept.
    const bool moved = pipeline_extent_valid &&
      (pipeline_xmin < catalog_xmin || pipeline_ymin < catalog_ymin ||
       pipeline_xmax > catalog_xmax || pipeline_ymax > catalog_ymax);
    if (moved)
    {
      // The extent of a moved coverage is computed from its outline and the moved points are
      // rounded to the scale factor: a margin keeps the points on its edges inside the octree
      const double padx = std::max(0.001 * (pipeline_xmax - pipeline_xmin), header->x_scale_factor);
      const double pady = std::max(0.001 * (pipeline_ymax - pipeline_ymin), header->y_scale_factor);
      h.min_x = pipeline_xmin - padx;
      h.min_y = pipeline_ymin - pady;
      h.max_x = pipeline_xmax + padx;
      h.max_y = pipeline_ymax + pady;
    }

    // The extent tells only what the stages reported, and only in X and Y: normalize() and a
    // matrix that changes Z alone leave it as it is, a callback() reports nothing, and the Z
    // range of a data.frame is not known before it is read. The header received here is the one
    // of the first chunk. When the pipeline is not streamed, the stages upstream have already
    // processed that chunk, so its header tells where they put its points, on the three axes.
    // When the pipeline is streamed, no stage moves the points and the header is the one of the
    // first file, inside the collection's box.
    // The other chunks are not known yet. The box is what the writer expects, not a promise: it
    // rebuilds its octree if a point falls outside (COPCwriter::grow_octree()).
    include_range(h.min_x, h.max_x, header->min_x, header->max_x);
    include_range(h.min_y, h.max_y, header->min_y, header->max_y);
    include_range(h.min_z, h.max_z, header->min_z, header->max_z);
  }

  try
  {
    lasio = new LASio();
    lasio->init(&h);
    lasio->set_copc_max_depth(copc_depth);
    lasio->set_copc_density(copc_density);
    lasio->set_use_new_copc_writer(experimental_writer);
    lasio->set_copc_max_extra_depth(copc_max_extra_depth);
    lasio->set_copc_max_points_per_chunk(copc_max_points_per_chunk);
    if (copc_bbox_set)
    {
      lasio->set_bbox_override(copc_bbox_xmin, copc_bbox_ymin, copc_bbox_zmin,
                               copc_bbox_xmax, copc_bbox_ymax, copc_bbox_zmax);
    }
  }
  catch (const std::exception& e)
  {
    last_error = e.what();
    return false;
  }

  return true;
}

bool LASRlaswriter::set_chunk(Chunk& chunk)
{
  // The whole chunk and not only its bounds: is_buffer_point() needs the region the chunk was asked
  // for, and whether a stage moved the points
  Stage::set_chunk(chunk);

  // Without a buffer every point the reader returns is written. Strict-clip
  // chunks (EPT partitions) are the exception: the reader flags a point lying
  // on a seam shared by two chunks as buffered in all chunks but one, and
  // writing it anyway would duplicate it. This is decided per chunk so the
  // user's keep_buffer is not overwritten.
  keep_all = keep_buffer || (chunk.buffer == 0 && !chunk.strict_clip);
  circular = chunk.shape == ShapeType::CIRCLE;
  aoi = chunk.aoi;
  return true;
}

bool LASRlaswriter::write()
{
  // Merged writers stay open across chunks. A separate output must be fully
  // flushed before Engine::run() can report success for this chunk.
  if (merged || lasio == nullptr) return true;
  try
  {
    if (lasio->finish()) return true;
    last_error = "Failed to finalize LAS output: " + ofile;
  }
  catch (const std::exception& e)
  {
    last_error = e.what();
  }
  return false;
}

// A merged output is written by every chunk and finished once, after the last one, by the run
// (Engine::finish()): a failure is the error of the run. lasio->finish() returns false when a LAS
// or LAZ file could not be completed, and throws the error LASlib raised while finishing it (once
// the writer is released) or when the COPC writer could not finalise its file, which it then
// removes. A separate output was finished by write().
bool LASRlaswriter::finish()
{
  if (lasio == nullptr) return true;

  bool success = false;
  try
  {
    success = lasio->finish();
    if (!success) last_error = "Failed to finalize LAS output: " + ofile;
  }
  catch (const std::exception& e)
  {
    last_error = e.what();
  }

  delete lasio;
  lasio = nullptr;
  return success;
}

void LASRlaswriter::clear(bool last)
{
  // In clear we are testing:
  // - is it the last call to clear? If yes we can clear everything
  // - are we writing in merge mode? If yes we need to keep the LASwriter. Otherwise we can clean
  //   a new writer will be created at next iteration
  //
  // This is cleanup. An output still open here belongs to a chunk or a run that failed or was
  // interrupted, whose error is already known: write() or finish() would have finished it
  // otherwise. It is closed as it is, which never throws and does not replace that error: a file
  // that could not be closed is reported in a warning.
  if (!merged || last)
  {
    if (lasio)
    {
      try
      {
        if (!lasio->finish())
          warning("write_las: the output '%s' could not be finished\n", ofile.c_str());
      }
      catch (const std::exception& e)
      {
        warning("write_las: the output '%s' could not be finished: %s\n", ofile.c_str(), e.what());
      }
      catch (...)
      {
      }
      delete lasio;
      lasio = nullptr;
    }
  }
}

void LASRlaswriter::clean_copc_ext(std::string& path)
{
  const std::string suffix = ".copc.las";
  const std::string toRemove = ".copc";

  // Check if the path ends with .copc.las
  if (path.size() >= suffix.size() && path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0)
  {
    path.erase(path.size() - suffix.size(), toRemove.size()); // Remove .copc
  }
}
