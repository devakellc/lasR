test_that("normalization discards points without non-degenerate TIN support",
{
  # Jitter lets Delaunator triangulate these points, but their original XY
  # coordinates are collinear and cannot define an interpolation surface.
  points = data.frame(
    X = c(0, 1, 2, 1, 3),
    Y = c(0, 1, 2, 1, 2),
    Z = c(1469.25, 1470.25, 1471.25, 1475.25, 1475.25),
    Classification = c(2L, 2L, 2L, 1L, 1L),
    ReturnNumber = 1L,
    NumberOfReturns = 1L
  )
  source = exec(write_las(tempfile(fileext = ".las")), on = points)

  for (input in list(points, source))
  {
    mesh = triangulate(filter = keep_ground())
    output = tempfile(fileext = ".laz")
    pipeline = mesh + transform_with(mesh) + write_las(output)

    expect_null(exec(pipeline, on = input))
    expect_false(file.exists(output))
  }
})

test_that("degenerate triangles do not overwrite supported normalized heights",
{
  # The flat surface has a collinear edge and a duplicate ground location.
  # The final canopy point is outside the convex hull and must be discarded.
  points = data.frame(
    X = c(0, 1, 2, 0, 2, 0, 1, 3),
    Y = c(0, 0, 0, 2, 2, 0, 1, 3),
    Z = c(rep(1469.25, 6), 1474.25, 1474.25),
    Classification = c(rep(2L, 6), 1L, 1L),
    ReturnNumber = 1L,
    NumberOfReturns = 1L
  )
  source = exec(write_las(tempfile(fileext = ".las")), on = points)

  for (input in list(points, source))
  {
    for (attribute in c("", "HAG"))
    {
      mesh = triangulate(filter = keep_ground())
      pipeline = mesh
      if (nzchar(attribute))
        pipeline = pipeline + add_extrabytes("int", "HAG", "Height Above Ground")
      pipeline = pipeline + transform_with(mesh, store_in_attribute = attribute)
      output = exec(pipeline + write_las(tempfile(fileext = ".laz")), on = input)
      result = read_las(output)

      expect_equal(result$X, points$X[1:7])
      expect_equal(result$Y, points$Y[1:7])
      if (nzchar(attribute))
      {
        expect_equal(result$HAG, c(rep(0, 6), 5))
        expect_equal(result$Z, points$Z[1:7])
      }
      else
      {
        expect_equal(result$Z, c(rep(0, 6), 5))
      }
    }
  }
})

test_that("normalization of collinear ground points also handles lidR LAS input",
{
  skip_if_not_installed("lidR")

  points = data.frame(
    X = c(0, 1, 2, 1),
    Y = c(0, 1, 2, 1),
    Z = c(1469.25, 1470.25, 1471.25, 1475.25),
    Classification = c(2L, 2L, 2L, 1L),
    ReturnNumber = 1L,
    NumberOfReturns = 1L
  )
  source = exec(write_las(tempfile(fileext = ".las")), on = points)
  # lidR is optional, as in test-lidR-compatibility.R.
  input = eval(parse(text = "lidR::readLAS(source)"))
  mesh = triangulate(filter = keep_ground())
  output = tempfile(fileext = ".laz")
  pipeline = mesh + transform_with(mesh) + write_las(output)

  expect_null(exec(pipeline, on = input))
  expect_false(file.exists(output))
})

test_that("thin triangles do not produce invalid heights at UTM or longitude/latitude coordinates",
{
  # A real coordinate is scale * X + offset rounded to a double. Three points on an oblique line
  # then make a triangle about 1e-9 m thick rather than a triangle of zero area, and a point one
  # centimetre off a line makes a triangle a few hundredths of a millimetre thick. A point within
  # 0.14 mm of such a triangle is interpolated in it: extrapolated, it was off by metres in the
  # second case and by hundreds of kilometres in the first. The same lattice is also placed at
  # longitude/latitude, where that tolerance is about 15 m.
  # Centimetres from (273000, 5274000).
  ground = matrix(byrow = TRUE, ncol = 3, data = c(
    # South edge of the hull: three points on one line of direction (3.07 m, 0.01 m). Once
    # rounded, the middle one is 6e-10 m inside the chord of the two others.
    1003, 1002, 146925,
    1310, 1003, 147085,
    1924, 1005, 146941,
    # Inside.
    1137, 1352, 147012,
    1481, 1294, 147101,
    1766, 1403, 147055,
    1245, 1688, 147131,
    1602, 1731, 147088,
    1931, 1647, 147022,
    # Two ground returns at the same XY.
    1452, 1531, 147011,
    1452, 1531, 147045,
    # North edge of the hull: the middle point is 0.03 mm inside the chord of the two others. It is
    # the highest ground point and they are the lowest.
    1068, 2019, 146905,
    1111, 2020, 147391,
    1368, 2026, 146905,
    1895, 2030, 147063))
  canopy = matrix(byrow = TRUE, ncol = 2, data = c(
    # Outside the hull. This lower left corner also gives the data.frame round offsets.
    1000, 1000,
    # On the south line: between two ground points, then above the middle ground point.
    1617, 1004,
    1310, 1003,
    # 0.03 to 0.13 mm off the south line, on either side.
    1309, 1003,
    1311, 1003,
    1616, 1004,
    1618, 1004,
    1314, 1003,
    # Above the two ground returns.
    1452, 1531,
    # 0.03 to 0.13 mm off the north chord, on either side. The first one is a cell centre of the
    # raster below.
    1325, 2025,
    1196, 2022,
    1154, 2021,
    # Well inside, then outside the hull.
    1500, 1500,
    1300, 1800,
    2500, 2500))
  nground = nrow(ground)
  points = data.frame(
    X = 273000 + c(ground[, 1], canopy[, 1])/100,
    Y = 5274000 + c(ground[, 2], canopy[, 2])/100,
    Z = c(ground[, 3]/100, rep(1480.37, nrow(canopy))),
    Classification = rep(c(2L, 1L), c(nground, nrow(canopy))),
    ReturnNumber = 1L,
    NumberOfReturns = 1L,
    PointSourceID = seq_len(nground + nrow(canopy))
  )
  source = exec(write_las(tempfile(fileext = ".las")), on = points)
  # One unit of the lattice is 1e-7 degree (about 1 cm) on both axes: the collinear points stay
  # collinear and the north edge keeps its thin triangle.
  lonlat = points
  lonlat$X = -70.92 + c(ground[, 1], canopy[, 1]) * 1e-7
  lonlat$Y = 47.60 + c(ground[, 2], canopy[, 2]) * 1e-7
  attr(lonlat, "accuracy") = c(1e-7, 1e-7, 0.01)
  zrange = range(ground[, 3])/100
  outside = nground + c(1L, 15L)
  twins = 10:11
  # A point next to a thin triangle takes the ground elevation of the triangle that contains it,
  # which follows the ground points of the south line and of the north edge. A point outside the
  # hull takes the value of the triangle that extrapolates it the least. The second of the three
  # points next to the north chord is 0.13 mm outside the hull: in metres only the thin triangle
  # reaches it and it takes the elevation of the chord; in degrees the triangle on the other side
  # of the thin one reaches it too, extrapolates it less and gives the elevation of their edge.
  near = nground + c(2:8, 10:12)
  near_elevation = c(1470.13, 1470.85, 1470.84, 1470.85, 1470.13, 1470.13, 1470.84,
                     1469.86, 1469.05, 1473.10)
  near_elevation_lonlat = replace(near_elevation, 9, 1472.30)

  for (input in list(points, source, lonlat))
  {
    expected = if (identical(input, lonlat)) near_elevation_lonlat else near_elevation
    for (attribute in c("", "HAG"))
    {
      mesh = triangulate(filter = keep_ground())
      pipeline = mesh
      if (nzchar(attribute))
        pipeline = pipeline + add_extrabytes("int", "HAG", "Height Above Ground")
      pipeline = pipeline + transform_with(mesh, store_in_attribute = attribute)
      output = exec(pipeline + write_las(tempfile(fileext = ".laz")), on = input)
      result = read_las(output)

      id = result$PointSourceID
      height = if (nzchar(attribute)) result$HAG else result$Z
      elevation = points$Z[id] - height

      # No point is lost but the two outside the hull.
      expect_equal(id, setdiff(points$PointSourceID, outside))
      expect_true(all(is.finite(height)))
      expect_gte(min(elevation), zrange[1] - 0.001)
      expect_lte(max(elevation), zrange[2] + 0.001)
      # A ground point is at height 0, or at the height of the other return at its XY.
      expect_equal(height[id <= nground & !id %in% twins], rep(0, nground - 2L))
      expect_lte(max(abs(height[id %in% twins])), 0.341)
      expect_lte(max(abs(elevation[match(near, id)] - expected)), 0.011)
    }
  }

  # The same triangles rasterized.
  mesh = triangulate(filter = keep_ground())
  dtm = exec(mesh + rasterize(0.5, mesh), on = points)
  dtm = dtm[]
  dtm = dtm[!is.na(dtm)]
  expect_gt(length(dtm), 300)
  expect_true(all(is.finite(dtm)))
  expect_gte(min(dtm), zrange[1] - 0.001)
  expect_lte(max(dtm), zrange[2] + 0.001)
})

test_that("normalization gives the same heights in metres and in degrees",
{
  # A smooth sloped terrain in UTM coordinates, and the same points reprojected to longitude/latitude.
  # Validity criteria that are lengths in coordinate units would differ by five orders of magnitude.
  side = 30
  r2 = function(n, offset) cbind((offset + 0.7548776662466927 * seq_len(n)) %% 1,
                                 (offset + 0.5698402909980532 * seq_len(n)) %% 1)
  ground = r2(side^2, 0.5) * side
  other = 1 + r2(side^2 / 2, 0.25) * (side - 2)
  x = c(ground[, 1], other[, 1])
  y = c(ground[, 2], other[, 2])
  above = c(rep(0, nrow(ground)), 5 + 20 * other[, 1] / side)
  points = data.frame(
    X = round(500000 + x, 2),
    Y = round(5000000 + y, 2),
    Z = round(100 + 0.35 * x + 8 * sin(x / 23) + 6 * cos(y / 17) + above, 2),
    Classification = rep(c(2L, 1L), c(nrow(ground), nrow(other))),
    ReturnNumber = 1L,
    NumberOfReturns = 1L,
    gpstime = as.numeric(seq_along(x))
  )
  projected = exec(set_crs(32618) + write_las(tempfile(fileext = ".las")), on = points)
  geographic = exec(transform_crs(4326) + write_las(tempfile(fileext = ".las")), on = projected)

  height = function(file)
  {
    mesh = triangulate(filter = keep_ground())
    result = read_las(exec(mesh + transform_with(mesh) + write_las(tempfile(fileext = ".las")), on = file))
    setNames(result$Z, result$gpstime)
  }
  metres = height(projected)
  degrees = height(geographic)

  expect_equal(length(metres), nrow(points))
  expect_setequal(names(degrees), names(metres))
  # The two triangulations differ slightly (a degree of longitude is shorter than a degree of
  # latitude), so a few heights differ by a centimetre.
  difference = abs(degrees[names(metres)] - metres)
  expect_lte(unname(quantile(difference, 0.99)), 0.02)
  expect_lte(max(difference), 0.1)
})
