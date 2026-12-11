#include "multireader.h"

#include "Fileio.h"

#include <algorithm>
#include <cmath>

// Same name with another type, scale or offset would be decoded against the wrong Attribute
static bool same_representation(const Attribute& a, const Attribute& b)
{
  return a.type == b.type && a.scale_factor == b.scale_factor && a.value_offset == b.value_offset;
}

static bool same_quantization(const Header& a, const Header* b)
{
  return a.x_scale_factor == b->x_scale_factor && a.y_scale_factor == b->y_scale_factor && a.z_scale_factor == b->z_scale_factor &&
         a.x_offset == b->x_offset && a.y_offset == b->y_offset && a.z_offset == b->z_offset;
}

// The source wrote its own integer coordinates
static void requantize(Point* p, const Header& from, const Header* to)
{
  p->set_X((int)std::round((p->get_X() * from.x_scale_factor + from.x_offset - to->x_offset) / to->x_scale_factor));
  p->set_Y((int)std::round((p->get_Y() * from.y_scale_factor + from.y_offset - to->y_offset) / to->y_scale_factor));
  p->set_Z((int)std::round((p->get_Z() * from.z_scale_factor + from.z_offset - to->z_offset) / to->z_scale_factor));
}

LASRmultireader::StrictClipDecision LASRmultireader::strict_clip_decide(
    double px, double py,
    double xmin, double xmax, double ymin, double ymax,
    double buffer, double catalog_xmax, double catalog_ymax)
{
  const double bxmin = xmin - buffer;
  const double bxmax = xmax + buffer;
  const double bymin = ymin - buffer;
  const double bymax = ymax + buffer;
  if (px < bxmin || px > bxmax || py < bymin || py > bymax) return DROP;
  bool owns_x = (px >= xmin) && (px < xmax || (px == xmax && xmax == catalog_xmax));
  bool owns_y = (py >= ymin) && (py < ymax || (py == ymax && ymax == catalog_ymax));
  return (owns_x && owns_y) ? CORE : BUFFERED;
}

LASRmultireader::LASRmultireader()
{
  header = nullptr;
  current_source = 0;
  streaming = true;
  chunk_strict_clip = false;
  catalog_xmax = 0;
  catalog_ymax = 0;
}

LASRmultireader::LASRmultireader(const LASRmultireader& other) : Stage(other)
{
  // The sources are rebuilt by set_chunk on the clone
  header = nullptr;
  current_source = 0;
  streaming = other.streaming;
  chunk_strict_clip = false;
  catalog_xmax = 0;
  catalog_ymax = 0;
}

bool LASRmultireader::set_chunk(Chunk& chunk)
{
  Stage::set_chunk(chunk);

  sources.clear();
  current_source = 0;
  chunk_strict_clip = chunk.strict_clip;
  catalog_xmax = chunk.catalog_xmax;
  catalog_ymax = chunk.catalog_ymax;

  try
  {
    if (!build_sources(chunk)) return false;
  }
  catch (const std::exception& e)
  {
    last_error = e.what();
    return false;
  }

  return true;
}

bool LASRmultireader::process(Header*& header)
{
  if (header != nullptr) return true;
  if (sources.empty()) { last_error = "the reader requires at least one source in the chunk"; return false; }

  header = new Header;
  this->header = header;

  try
  {
    sources[0].second->populate_header(header);

    int64_t npoints = header->number_of_point_records;
    others = std::vector<Header>(sources.size() - 1);
    for (size_t i = 1 ; i < sources.size() ; i++)
    {
      Header& other = others[i-1];
      sources[i].second->populate_header(&other);
      npoints += other.number_of_point_records;
    }
    header->number_of_point_records = npoints;

    if (!others.empty())
    {
      AttributeSchema merged;
      for (const auto& attribute : header->schema.attributes)
      {
        // X Y Z are requantized
        bool xyz = attribute.name == "X" || attribute.name == "Y" || attribute.name == "Z";
        bool in_all = true;
        for (const auto& other : others)
        {
          const Attribute* match = other.schema.find_attribute(attribute.name);
          if (!match || (!xyz && !same_representation(*match, attribute))) { in_all = false; break; }
        }

        if (in_all) merged.add_attribute(attribute);
        else merged.unshared.push_back(attribute.name);
      }

      // What only the other sources have is not in the chunk either. Both are recorded so that a
      // stage asked for one of them can tell it from an attribute that no source has
      for (const auto& other : others)
      {
        for (const auto& attribute : other.schema.attributes)
        {
          bool known = merged.has_attribute(attribute.name) ||
                       std::find(merged.unshared.begin(), merged.unshared.end(), attribute.name) != merged.unshared.end();
          if (!known) merged.unshared.push_back(attribute.name);
        }
      }

      header->schema = merged;
    }
  }
  catch (const std::exception& e)
  {
    last_error = e.what();
    return false;
  }

  return true;
}

// Streaming mode
bool LASRmultireader::process(Point*& point)
{
  if (point == nullptr)
    point = new Point(&header->schema);

  AOIposition position = AOI_INSIDE;

  do
  {
    bool got = false;
    try
    {
      while (current_source < sources.size())
      {
        if (sources[current_source].second->read_point(point)) { got = true; break; }
        current_source++;
      }
    }
    catch (const std::exception& e)
    {
      // A source that throws while it reads (the fetch of an EPT tile ran out of memory) fails the
      // chunk like one that throws while it is opened, instead of unwinding through the engine
      last_error = e.what();
      delete point;
      point = nullptr;
      return false;
    }

    if (got)
    {
      if (current_source > 0 && !same_quantization(others[current_source-1], header))
        requantize(point, others[current_source-1], header);

      // A cell of a partitioned endpoint owns the points of its seams once: the buffer is what the
      // other cells own, beyond it nothing is read
      if (chunk_strict_clip)
      {
        StrictClipDecision decision = strict_clip_decide(point->get_x(), point->get_y(), xmin, xmax, ymin, ymax, buffer, catalog_xmax, catalog_ymax);
        if (decision == DROP)
        {
          position = AOI_OUTSIDE;
        }
        else
        {
          position = aoi_position(point->get_x(), point->get_y());
          if (position != AOI_INSIDE || decision == BUFFERED)
            point->set_buffered();
        }
      }
      // The chunk is the cheapest test and the one that rejects most of a tile's points: the other
      // parts of the area of interest are not this chunk's whatever their position in the area
      else if (in_chunk(point->get_x(), point->get_y()))
      {
        position = aoi_position(point->get_x(), point->get_y());
        if (position != AOI_INSIDE || point->inside_buffer(xmin, ymin, xmax, ymax, circular))
          point->set_buffered();
      }
      else
      {
        position = AOI_OUTSIDE;
      }
    }
    else
    {
      delete point;
      point = nullptr;
    }
  } while (point != nullptr && (pointfilter.filter(point) || position == AOI_OUTSIDE));

  return true;
}

// In memory mode
bool LASRmultireader::process(PointCloud*& las)
{
  if (las != nullptr) { delete las; las = nullptr; }
  if (las == nullptr) las = new PointCloud(header);

  streaming = false;

  progress->reset();
  progress->set_total(header->number_of_point_records);
  progress->set_prefix(get_name());

  Point p(&header->schema);

  int64_t read = 0;
  for (size_t i = 0 ; i < sources.size() ; i++)
  {
    auto& source = sources[i];
    bool rescale = i > 0 && !same_quantization(others[i-1], header);

    for (;;)
    {
      // See process(Point*&)
      try { if (!source.second->read_point(&p)) break; }
      catch (const std::exception& e) { last_error = e.what(); return false; }

      if (progress->interrupted()) break;
      if (rescale) requantize(&p, others[i-1], header);
      if (pointfilter.filter(&p)) continue;

      if (chunk_strict_clip)
      {
        StrictClipDecision decision = strict_clip_decide(p.get_x(), p.get_y(), xmin, xmax, ymin, ymax, buffer, catalog_xmax, catalog_ymax);
        if (decision == DROP) continue;

        AOIposition position = aoi_position(p.get_x(), p.get_y());
        if (position == AOI_OUTSIDE) continue;

        if (position == AOI_BUFFER || decision == BUFFERED) p.set_buffered();
      }
      else
      {
        if (!in_chunk(p.get_x(), p.get_y())) continue;

        AOIposition position = aoi_position(p.get_x(), p.get_y());
        if (position == AOI_OUTSIDE) continue;

        if (position == AOI_BUFFER || p.inside_buffer(xmin, ymin, xmax, ymax, circular)) p.set_buffered();
      }
      if (!las->add_point(p)) return false;

      progress->update(read + source.second->p_count());
      progress->show();
    }
    read += source.second->p_count();
    if (progress->interrupted()) break;
  }

  progress->done();
  if (verbose) print(" Number of point read %d\n", las->npoints);

  if (verbose) print("Building a spatial index\n");
  las->update_header();

  return true;
}

LASRmultireader::~LASRmultireader()
{
}

void LASRmultireader::clear(bool)
{
  if (streaming && header)
  {
    delete header;
    header = nullptr;
  }
}
