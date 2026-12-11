#include "edit.h"

#include <algorithm>

LASRedit::LASRedit()
{
  first = true;
  value = 0;
}

// The attribute to edit must be in the chunk. A chunk read from several sources only has the
// attributes that all of them store the same way: say so when that is why the target is missing
bool LASRedit::has_target(const AttributeSchema* schema)
{
  if (schema->has_attribute(attribute)) return true;

  last_error = "No attribute '" + attribute + "' found";
  if (std::find(schema->unshared.begin(), schema->unshared.end(), attribute) != schema->unshared.end())
    last_error += ": every source of the chunk must have it with the same type, scale and offset";

  return false;
}

bool LASRedit::process(Point*& p)
{
  if (first)
  {
    if (!has_target(p->schema)) return false;
    first = false;
  }

  if (!pointfilter.filter(p))
    accessor(p, value);

  return true;
}

bool LASRedit::process(PointCloud*& las)
{
  // Checked before the loop, not on its first point: a read_point() loop left before its end keeps
  // the read cursor of the cloud open, and a cloud from read_cloud() outlives a failed run, so the
  // next pass over it would start after the point the edit failed on
  if (las->npoints > 0 && !has_target(&las->header->schema)) return false;

  while(las->read_point())
  {
    Point* p = &las->point;
    if (!pointfilter.filter(p))
      accessor(p, value);
  }

  return true;
}

bool LASRedit::set_parameters(const nlohmann::json& stage)
{
  attribute = stage.value("attribute", "");
  if (attribute == "x" || attribute == "X" ||
      attribute == "y" || attribute == "Y" ||
      attribute == "z" || attribute == "Z")
  {
    last_error = "Editing point coordinates is not allowed";
    return false;
  }
  value = stage.value("value", 0);
  accessor = AttributeAccessor(attribute);
  return true;
}

void LASRedit::clear(bool last)
{
  first = true;
  accessor.reset();
}
