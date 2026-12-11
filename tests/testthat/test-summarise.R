test_that("summary works with 1 file",
{
  f = system.file("extdata", "Example.las", package="lasR")

  read = reader_las()
  summ = summarise()
  pipeline = read + summ
  u = exec(pipeline, on = f)

  expect_type(u, "list")
  expect_equal(u$npoints, 30)
  expect_equal(u$npoints_per_return, c("1" = 26L, "2" = 4L))
  expect_equal(u$npoints_per_class, c( "1" = 27L, "2" = 3L))
  expect_equal(u$epsg, 26917)
})

test_that("summary preserves metric order",
{
  skip("no implemented")

  f <- system.file("extdata", "Example.las", package="lasR")
  p = summarise(metrics = c("z_max", "i_min", "r_mean", "n_median", "c_sd", "t_cv", "u_sum", "p_mode", "a_mean", "count", "z_p95", "R_sum", "B_mean", "z_above975"))
  ans = exec(p, on = f, noread = T)
  m = ans$metrics

  expect_equal(names(m), c("z_max", "i_min", "r_mean", "n_median", "c_sd", "t_cv", "u_sum", "p_mode", "a_mean", "count", "z_p95", "R_sum", "B_mean", "z_above975"))
})

test_that("summary works with 4 files",
{
  f = paste0(system.file(package="lasR"), "/extdata/bcts")
  f = list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)

  read = reader_las()
  summ = summarise()
  pipeline = read + summ
  u = exec(pipeline, on = f)

  expect_type(u, "list")
  expect_equal(u$npoints, 2834350)
  expect_equal(u$npoints_per_return, c(1981696L, 746460L, 101739L, 4455L), ignore_attr = TRUE)
  expect_equal(u$npoints_per_class, c(2684009L, 150341L), ignore_attr = TRUE)
})

test_that("summary works on non streaming mode with buffer",
{
  f = paste0(system.file(package="lasR"), "/extdata/bcts")
  f = list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)

  read = reader_las()
  summ = summarise()
  pipeline = read + summ
  u = exec(pipeline, on = f, buffer = 50)

  expect_type(u, "list")
  expect_equal(u$npoints, 2834350)
  expect_equal(u$npoints_per_return, c(1981696L, 746460L, 101739L, 4455L), ignore_attr = TRUE)
  expect_equal(u$npoints_per_class, c(2684009L, 150341L), ignore_attr = TRUE)
})

test_that("summary can compute metrics on multiple file",
{
  f = paste0(system.file(package="lasR"), "/extdata/bcts")
  f = list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)

  read = reader_las_circles(c(885100, 885100, 885100), c(629400, 629600, 629800), 11.28)
  metrics = summarise(metrics = c("z_mean", "z_p95", "i_median", "count"))
  pipeline = read + metrics

  info = lasR:::get_pipeline_info(pipeline)
  expect_false(info$streamable)

  u = exec(pipeline, on = f)

  expect_equal(dim(u$metrics), c(3, 4))
  expect_equal(u$npoints, sum(u$metrics$count))
})

test_that("summary reports area, point density and pulse density",
{
  f = system.file("extdata", "Example.las", package="lasR")

  read = reader_las()
  summ = summarise()
  pipeline = read + summ
  u = exec(pipeline, on = f)

  expect_false(is.null(u$area))
  expect_false(is.null(u$density))
  expect_false(is.null(u$pulse_density))

  expect_gt(u$area, 0)
  expect_equal(u$density, u$npoints / u$area)
  expect_equal(u$pulse_density, unname(u$npoints_per_return["1"]) / u$area)
  expect_gt(u$density, 0)
  expect_gt(u$pulse_density, 0)
})

test_that("summary pulse density uses first returns on multiple files",
{
  f = paste0(system.file(package="lasR"), "/extdata/bcts")
  f = list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)

  read = reader_las()
  summ = summarise()
  pipeline = read + summ
  u = exec(pipeline, on = f)

  expect_gt(u$area, 0)
  expect_equal(u$density, 2834350 / u$area)
  expect_equal(u$pulse_density, 1981696 / u$area)
})

test_that("summary area is the disc area for a circular query",
{
  f = system.file("extdata", "Topography.las", package="lasR")
  xc = 273400
  yc = 5274450
  r = 11.28

  pipeline = reader_circles(xc, yc, r) + summarise()
  u = exec(pipeline, on = f)

  las = read_las(f)
  inside = (las$X - xc)^2 + (las$Y - yc)^2 <= r^2
  n = sum(inside)
  nfirst = sum(inside & las$ReturnNumber == 1L)

  expect_equal(u$npoints, n)
  expect_equal(u$area, pi * r^2)
  expect_equal(u$density, n / (pi * r^2))
  expect_equal(u$pulse_density, nfirst / (pi * r^2))
})

test_that("summary area sums the disc areas of multiple circular queries",
{
  f = system.file("extdata", "Topography.las", package="lasR")
  xc = c(273400, 273500)
  yc = c(5274450, 5274550)
  r = c(11.28, 15)

  las = read_las(f)
  inside = (las$X - xc[1])^2 + (las$Y - yc[1])^2 <= r[1]^2 | (las$X - xc[2])^2 + (las$Y - yc[2])^2 <= r[2]^2
  n = sum(inside)

  # Streaming mode and non streaming mode (metrics) must report the same area
  for (metrics in list(NULL, "count"))
  {
    pipeline = reader_circles(xc, yc, r) + summarise(metrics = metrics)
    u = exec(pipeline, on = f)

    expect_equal(u$npoints, n)
    expect_equal(u$area, sum(pi * r^2))
    expect_equal(u$density, n / sum(pi * r^2))
  }
})

test_that("summary area is the rectangle area for a rectangular query",
{
  f = system.file("extdata", "Topography.las", package="lasR")

  las = read_las(f)
  n = sum(las$X >= 273400 & las$X <= 273450 & las$Y >= 5274450 & las$Y <= 5274520)

  pipeline = reader_rectangles(273400, 5274450, 273450, 5274520) + summarise()

  # The buffer is excluded from the area
  for (buffer in c(0, 20))
  {
    u = exec(pipeline, on = f, buffer = buffer)

    expect_equal(u$npoints, n)
    expect_equal(u$area, 50 * 70)
    expect_equal(u$density, n / (50 * 70))
  }
})

test_that("summary area ignores queries outside the coverage but within the buffer",
{
  f = system.file("extdata", "Topography.las", package="lasR")

  # The second query lies east of the file (xmax = 273642.9) but within the
  # buffer, so its chunk extent, once clipped to the coverage, is inverted.
  read = reader_rectangles(c(273400, 273650), c(5274450, 5274450), c(273450, 273660), c(5274520, 5274460))
  u = exec(read + summarise(), on = f, buffer = 20)
  expect_equal(u$area, 50 * 70)
  expect_equal(u$density, u$npoints / (50 * 70))

  read = reader_circles(c(273400, 273660), c(5274450, 5274450), 5)
  u = exec(read + summarise(), on = f, buffer = 20)
  expect_equal(u$area, pi * 5^2)
  expect_equal(u$density, u$npoints / (pi * 5^2))
})

test_that("summary area ignores circles north or south of the coverage but within the buffer",
{
  f = system.file("extdata", "Topography.las", package="lasR")
  las = read_las(f)
  ymin = min(las$Y)
  ymax = max(las$Y)

  # The second circle lies wholly north (then south) of the file but within the
  # buffer: its chunk extent, once clipped to the coverage, is inverted in y only.
  # It selects no point and must not add a disc to the area.
  for (yc in c(ymax + 8, ymin - 8))
  {
    read = reader_circles(c(273400, 273500), c(5274450, yc), c(11.28, 5))
    u = exec(read + summarise(), on = f, buffer = 20)

    n = sum((las$X - 273400)^2 + (las$Y - 5274450)^2 <= 11.28^2)
    expect_equal(u$npoints, n)
    expect_equal(u$area, pi * 11.28^2)
    expect_equal(u$density, n / (pi * 11.28^2))
  }
})

test_that("summary area of a circle crossing the coverage edge is the area of the selected region",
{
  f = system.file("extdata", "Topography.las", package="lasR")
  las = read_las(f)
  ext = c(min(las$X), min(las$Y), max(las$X), max(las$Y))
  r = 11.28

  # A circular query crossing the edge of the coverage is clipped to the
  # coverage. The readers read the disc of the query itself, not the disc
  # inscribed in the clipped extent (which is moved and shrunk), so the points
  # selected are those of the disc of the query within the coverage. Compute
  # that region, its area (numerical integration of the width of the disc
  # column by column, split where the coverage edge cuts the circle) and its
  # point count independently.
  selected_region = function(xc, yc)
  {
    bx = c(max(xc - r, ext[1]), min(xc + r, ext[3]))
    by = c(max(yc - r, ext[2]), min(yc + r, ext[4]))
    s = function(x) sqrt(pmax(r^2 - (x - xc)^2, 0))
    len = function(x) pmax(0, pmin(by[2], yc + s(x)) - pmax(by[1], yc - s(x)))
    cuts = xc + c(-1, 1) * sqrt(max(r^2 - (by[2] - yc)^2, 0))
    cuts = c(cuts, xc + c(-1, 1) * sqrt(max(r^2 - (yc - by[1])^2, 0)))
    brk = sort(unique(c(bx, cuts[cuts > bx[1] & cuts < bx[2]])))
    area = 0
    for (j in seq_len(length(brk) - 1))
      area = area + stats::integrate(len, brk[j], brk[j + 1], rel.tol = 1e-11)$value
    keep = las$X >= bx[1] & las$X <= bx[2] & las$Y >= by[1] & las$Y <= by[2] & (las$X - xc)^2 + (las$Y - yc)^2 <= r^2
    list(area = area, n = sum(keep), full = pi * r^2)
  }

  # North and south edges (clipped in y), inside and outside the edge, and the
  # east edge (clipped in x)
  xc = c(273500, 273500, 273500, 273500, ext[3] - 3)
  yc = c(ext[4] - 3, ext[4] + 5, ext[4] + 9, ext[2] + 5, 5274500)

  for (i in seq_along(xc))
  {
    expected = selected_region(xc[i], yc[i])
    u = exec(reader_circles(xc[i], yc[i], r) + summarise(), on = f)

    expect_lt(expected$area, expected$full)
    expect_equal(u$npoints, expected$n)
    expect_equal(u$area, expected$area)
    expect_equal(u$density, expected$n / expected$area)
  }
})

test_that("summary counts and measures a circular query moved by transform_with() or transform_crs()",
{
  # After a move the disc was taken from the region of the query, which the moves leave where the
  # points were read: summarise() counted no point and no area. The points are told by the flag the
  # reader set, and the area is that of the moved disc (or of the moved outline of the disc when the
  # move does not keep it a circle), in the units of the moved coordinates.
  f = system.file("extdata", "Megaplot.las", package="lasR")
  las = read_las(f)
  xc = 684800
  yc = 5017900
  r = 10
  n = sum((las$X - xc)^2 + (las$Y - yc)^2 <= r^2)
  expect_equal(n, 507)
  read = reader_circles(xc, yc, r)

  u = exec(read + summarise(), on = f)
  expect_equal(u$npoints, n)
  expect_equal(u$area, pi * r^2)

  # Moves that keep a circle a circle, then two that do not: a stretch along x that doubles the
  # areas and a shear that keeps them
  translation = diag(4)
  translation[1, 4] = 1000
  angle = pi / 7
  rotation = diag(4)
  rotation[1:2, 1:2] = matrix(c(cos(angle), sin(angle), -sin(angle), cos(angle)), nrow = 2)
  rotation[1:2, 4] = c(1000, -2000)
  stretch = diag(c(2, 1, 1, 1))
  shear = diag(4)
  shear[1, 2] = 0.5

  # The outline of a circle that a move does not keep a circle has 720 vertices on the circle: its
  # area is short of the disc's by 1.3e-5 of it, and never more than the disc's (but for the
  # rounding of the moved radius of a circle, 1e-11 of it here)
  for (move in list(list(translation, 1), list(rotation, 1), list(stretch, 2), list(shear, 1)))
  {
    mat = load_matrix(move[[1]], check = FALSE)
    u = exec(read + mat + transform_with(mat) + summarise(), on = f)$summary
    disc = move[[2]] * pi * r^2
    expect_equal(u$npoints, n)
    expect_lte(u$area, disc * (1 + 1e-9))
    expect_gt(u$area, disc * (1 - 2e-5))
    expect_equal(u$density, n / u$area)
  }

  # A reprojection: the area is that of the reprojected disc, measured here on a polygon of 3600
  # vertices reprojected with sf. A rotation after it keeps that area.
  skip_if_not_installed("sf")
  theta = seq(0, 2 * pi, length.out = 3601)
  disc = sf::st_sfc(sf::st_polygon(list(cbind(xc + r * cos(theta), yc + r * sin(theta)))), crs = sf::st_crs(exec(summarise(), on = f, noread = TRUE)$crs))
  xy = sf::st_coordinates(sf::st_transform(disc, 3857))[, 1:2]
  xy = sweep(xy, 2, xy[1, ]) # relative to a vertex: the products of the shoelace would cancel
  expected = abs(sum(xy[-nrow(xy), 1] * xy[-1, 2] - xy[-1, 1] * xy[-nrow(xy), 2])) / 2
  expect_gt(expected, 1.5 * pi * r^2) # Web Mercator enlarges the areas at this latitude

  mat = load_matrix(rotation, check = FALSE)
  for (pipeline in list(read + transform_crs(3857) + summarise(), read + transform_crs(3857) + mat + transform_with(mat) + summarise()))
  {
    u = exec(pipeline, on = f)
    if (!is.null(u$summary)) u = u$summary # load_matrix() returns its matrix too
    expect_equal(u$npoints, n)
    expect_equal(u$area, expected, tolerance = 1e-4)
  }
})

test_that("summary area of a circle crossing the coverage edge after a move",
{
  f = system.file("extdata", "Topography.las", package="lasR")
  las = read_las(f)
  ext = c(min(las$X), min(las$Y), max(las$X), max(las$Y))
  r = 11.28

  translation = load_matrix(rbind(c(1, 0, 0, 1000), c(0, 1, 0, -500), c(0, 0, 1, 0), c(0, 0, 0, 1)), check = FALSE)
  stretch = load_matrix(diag(c(2, 1, 1, 1)), check = FALSE)
  angle = pi / 7
  rotation = diag(4)
  rotation[1:2, 1:2] = matrix(c(cos(angle), sin(angle), -sin(angle), cos(angle)), nrow = 2)
  rotation = load_matrix(rotation, check = FALSE)

  # North and east edges
  for (center in list(c(273500, ext[4] - 3), c(ext[3] - 3, 5274500)))
  {
    read = reader_circles(center[1], center[2], r)
    ref = exec(read + summarise(), on = f)
    expect_lt(ref$area, pi * r^2)

    for (buffer in c(0, 20))
    {
      # The edges of the coverage stay parallel to the axes: the area is exact, with or without the
      # part of the disc that the buffer reaches beyond the edge
      u = exec(read + translation + transform_with(translation) + summarise(), on = f, buffer = buffer)$summary
      expect_equal(u$npoints, ref$npoints)
      expect_equal(u$area, ref$area)

      u = exec(read + stretch + transform_with(stretch) + summarise(), on = f, buffer = buffer)$summary
      expect_equal(u$npoints, ref$npoints)
      expect_equal(u$area, 2 * ref$area, tolerance = 1e-4)

      # A rotation turns the edge: the area is measured within the bounding box of the rotated
      # coverage, which can hold a part of the disc outside the data
      u = exec(read + rotation + transform_with(rotation) + summarise(), on = f, buffer = buffer)$summary
      expect_equal(u$npoints, ref$npoints)
      expect_gte(u$area, ref$area * (1 - 1e-9))
      expect_lte(u$area, pi * r^2 * (1 + 1e-9))
    }
  }
})
