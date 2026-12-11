test_that("a circle enclosing a tile preserves its full point population",
{
  f <- system.file("extdata", "Megaplot.las", package = "lasR")
  reference <- exec(summarise(), on = f, progress = FALSE)$npoints
  query <- reader_circles(684876.6, 5017902, 8000)

  for (buffer in c(0, 20))
  {
    streamed <- exec(query + summarise(), on = f, buffer = buffer,
                     progress = FALSE)
    loaded <- exec(query + sort_points() + summarise(), on = f,
                   buffer = buffer, progress = FALSE)
    expect_equal(streamed$npoints, reference)
    expect_equal(loaded$npoints, reference)

    output <- exec(query + write_las(tempfile(fileext = ".las")), on = f,
                   buffer = buffer, progress = FALSE)
    expect_equal(exec(summarise(), on = output, progress = FALSE)$npoints,
                 reference)
    unlink(output)
  }
})

test_that("partially overlapping circles keep their requested geometry",
{
  points <- expand.grid(X = as.numeric(0:20), Y = as.numeric(0:16))
  points$Z <- points$X + points$Y + 1
  f <- exec(write_las(tempfile(fileext = ".las")), on = points,
            progress = FALSE)
  on.exit(unlink(f))
  cases <- list(c(0, 4, 9), c(-3, 8, 7), c(18, 15, 6))

  for (circle in cases)
  {
    expected <- points[(points$X - circle[1])^2 +
                       (points$Y - circle[2])^2 <= circle[3]^2, ]
    query <- reader_circles(circle[1], circle[2], circle[3])
    for (input in list(points, f))
    {
      for (buffer in c(0, 3))
      {
        output <- exec(query + write_las(tempfile(fileext = ".las")),
                       on = input, buffer = buffer, progress = FALSE)
        actual <- exec(callback(function(data) data, expose = "xyz",
                                no_las_update = TRUE), on = output,
                       progress = FALSE)
        actual <- actual[order(actual$X, actual$Y), ]
        reference <- expected[order(expected$X, expected$Y), ]
        rownames(actual) <- rownames(reference) <- NULL
        expect_equal(unname(as.matrix(actual)), unname(as.matrix(reference)))
        expect_equal(exec(query + summarise(), on = input,
                          buffer = buffer, progress = FALSE)$npoints,
                     nrow(expected))
        unlink(output)
      }
    }
  }
})

test_that("large circular raster queries stay bounded by the data extent",
{
  skip_if_not_installed("terra")
  f <- system.file("extdata", "Megaplot.las", package = "lasR")
  reference <- exec(rasterize(1, "max"), on = f, progress = FALSE)

  for (buffer in c(0, 20))
  {
    # This query is far too large to allocate its entire raster bounding box.
    query <- reader_circles(684876.6, 5017902, 1e7)
    for (ofile in c(tempfile(fileext = ".tif"),
                    paste0(tempfile(), "_*.tif")))
    {
      actual <- exec(query + rasterize(1, "max", ofile = ofile), on = f,
                     buffer = buffer, progress = FALSE)
      expect_equal(as.vector(terra::ext(actual)),
                   as.vector(terra::ext(reference)))
      expect_equal(terra::values(actual), terra::values(reference))
      unlink(terra::sources(actual))
    }
  }
})

test_that("cropping a circular raster leaves its buffer mask in place",
{
  skip_if_not_installed("terra")
  points <- expand.grid(X = as.numeric(0:20), Y = as.numeric(0:16))
  points$Z <- points$X + points$Y + 1
  # Far-away points expand the reference coverage without entering the query.
  extended <- rbind(points, data.frame(X = c(-100, 100),
                                      Y = c(-100, 100), Z = 1))
  input <- exec(write_las(tempfile(fileext = ".las")), on = points,
                progress = FALSE)
  expanded <- exec(write_las(tempfile(fileext = ".las")), on = extended,
                   progress = FALSE)
  on.exit(unlink(c(input, expanded)))
  query <- reader_circles(0, 4, 9)
  for (ofile in c(tempfile(fileext = ".tif"),
                  paste0(tempfile(), "_*.tif")))
  {
    actual <- exec(query + rasterize(1, "z_mean", ofile = ofile), on = input,
                   buffer = 3, progress = FALSE)
    reference <- exec(query + rasterize(1, "z_mean"), on = expanded,
                      buffer = 3, progress = FALSE)
    reference <- terra::crop(reference, actual)
    expect_equal(as.vector(terra::ext(actual)),
                 as.vector(terra::ext(reference)))
    expect_equal(terra::values(actual), terra::values(reference))
    unlink(terra::sources(actual))
  }
})


test_that("circular raster crop bounds follow coordinate transformations",
{
  skip_if_not_installed("terra")
  points <- expand.grid(X = as.numeric(0:20), Y = as.numeric(0:20))
  points$Z <- points$X + 2 * points$Y
  translation <- diag(4)
  translation[1:2, 4] <- c(100, 200)
  rotation <- translation
  rotation[1:2, 1:2] <- matrix(c(0, 1, -1, 0), nrow = 2)

  for (mat in list(translation, rotation))
  {
    transformed <- points
    transformed[, c("X", "Y")] <- t(mat[1:2, 1:2] %*%
                                      t(points[, c("X", "Y")]) + mat[1:2, 4])
    for (center in list(c(10, 10), c(0, 10)))
    {
      new_center <- as.vector(mat[1:2, 1:2] %*% center + mat[1:2, 4])
      query <- reader_circles(center[1], center[2], 5)
      # The circular mask is only applied to a buffered raster
      for (buffer in c(0, 3))
      {
        reference <- exec(reader_circles(new_center[1], new_center[2], 5) +
                          rasterize(1, "max"), on = transformed,
                          buffer = buffer, progress = FALSE)
        for (ofile in c(tempfile(fileext = ".tif"),
                        paste0(tempfile(), "_*.tif")))
        {
          actual <- exec(query + transform_with(mat) +
                         rasterize(1, "max", ofile = ofile), on = points,
                         buffer = buffer, progress = FALSE)$rasterize
          expect_equal(as.vector(terra::ext(actual)),
                       as.vector(terra::ext(reference)))
          expect_equal(terra::values(actual), terra::values(reference))
          unlink(terra::sources(actual))
        }
      }
    }
  }
})

test_that("a rotated circle keeps its radius",
{
  # Every point is more than 5 cm away from the edge of the three circles:
  # the rotated coordinates are rounded to the centimetre.
  points <- expand.grid(X = 0:40 + 0.25, Y = 0:40 + 0.75)
  points$Z <- points$X + 2 * points$Y
  f <- exec(write_las(tempfile(fileext = ".las")), on = points,
            progress = FALSE)
  on.exit(unlink(f))
  angle <- pi / 6
  rotation <- diag(4)
  rotation[1:2, 1:2] <- matrix(c(cos(angle), sin(angle),
                                 -sin(angle), cos(angle)), nrow = 2)
  rotation[1:2, 4] <- c(100, 200)

  for (center in list(c(20, 20), c(0, 20), c(38, 3)))
  {
    expected <- sum((points$X - center[1])^2 +
                    (points$Y - center[2])^2 <= 7.65^2)
    query <- reader_circles(center[1], center[2], 7.65)
    for (input in list(points, f))
    {
      # The box of a rotated box is larger than the circle it was built for:
      # the points read in the buffer must not be counted with those of the
      # circle.
      for (buffer in c(0, 6))
      {
        ans <- exec(query + transform_with(rotation) + summarise() +
                    write_las(tempfile(fileext = ".las")), on = input,
                    buffer = buffer, progress = FALSE)
        expect_equal(ans$summary$npoints, expected)
        expect_equal(exec(summarise(), on = ans$write_las,
                          progress = FALSE)$npoints, expected)
        unlink(ans$write_las)
      }
    }
  }
})

test_that("a sheared circle keeps every point of the requested circle",
{
  # A matrix that is not a similarity turns the circle into a tilted ellipse,
  # and the moved coordinates are rounded to the centimetre. The stages after
  # it tell the points of the circle by the flag the reader set before the
  # move: with or without a buffer they count and write the points of the
  # circle and no other. Z numbers the points.
  points <- expand.grid(X = 0:40 + 0.25, Y = 0:40 + 0.75)
  points$Z <- as.numeric(seq_len(nrow(points)))
  f <- exec(write_las(tempfile(fileext = ".las")), on = points,
            progress = FALSE)
  on.exit(unlink(f))
  center <- c(20, 20)
  radius <- 7.65
  inside <- (points$X - center[1])^2 + (points$Y - center[2])^2 <= radius^2
  query <- reader_circles(center[1], center[2], radius)

  shear <- diag(4)
  shear[1, 2] <- 0.5
  mirror <- diag(c(-1, 1, 1, 1))
  angle <- pi / 6
  rotation <- diag(4)
  rotation[1:2, 1:2] <- matrix(c(cos(angle), sin(angle),
                                 -sin(angle), cos(angle)), nrow = 2)
  stretch <- diag(c(2, 1, 1, 1))

  # A shear, a shear that flips the orientation, a rotation after a stretch
  for (m in list(shear, mirror %*% shear, rotation %*% stretch))
  {
    for (input in list(points, f))
    {
      for (buffer in c(0, 0.01, 6))
      {
        mat <- load_matrix(m, check = FALSE)
        ans <- exec(query + mat + transform_with(mat) + summarise() +
                    write_las(tempfile(fileext = ".las")), on = input,
                    buffer = buffer, progress = FALSE)
        written <- read_las(ans$write_las, "xyz")
        expect_equal(ans$summary$npoints, sum(inside))
        expect_setequal(round(written$Z), points$Z[inside])
        unlink(ans$write_las)
      }
    }
  }
})

test_that("circular queries keep their geometry on an EPT endpoint",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  points <- read_las(ept, "xyz")

  # One circle across an edge of the endpoint, one centred past its corner
  for (circle in list(c(273360, 5274500, 50), c(273650, 5274650, 60)))
  {
    expected <- sum((points$X - circle[1])^2 +
                    (points$Y - circle[2])^2 <= circle[3]^2)
    expect_gt(expected, 0)
    query <- reader_circles(circle[1], circle[2], circle[3])
    for (buffer in c(0, 20))
    {
      streamed <- exec(query + summarise(), on = ept, buffer = buffer,
                       progress = FALSE)
      loaded <- exec(query + sort_points() + summarise(), on = ept,
                     buffer = buffer, progress = FALSE)
      expect_equal(streamed$npoints, expected)
      expect_equal(loaded$npoints, expected)

      output <- exec(query + write_las(tempfile(fileext = ".las")), on = ept,
                     buffer = buffer, progress = FALSE)
      expect_equal(exec(summarise(), on = output, progress = FALSE)$npoints,
                   expected)
      unlink(output)
    }
  }
})

test_that("a circular query clipped by an area of interest keeps its geometry",
{
  # reader_circles() takes no area of interest and reader_polygons() queries
  # rectangles, but the engine reads an area of interest next to any query.
  # It is given here the way a pipeline file gives it.
  f <- system.file("extdata", "Topography.las", package = "lasR")
  points <- read_las(f, "xyz")
  circle <- c(273360, 5274500, 50)
  aoi <- paste0("POLYGON((273357 5274357, 273400.0005 5274357, ",
                "273400.0005 5274643, 273357 5274643, 273357 5274357))")
  expected <- sum((points$X - circle[1])^2 +
                  (points$Y - circle[2])^2 <= circle[3]^2 &
                  points$X < 273400.0005)
  expect_gt(expected, 0)

  for (buffer in c(0, 20))
  {
    options <- lasR:::parse_options(f, NULL, buffer = buffer, progress = FALSE)
    json <- lasR:::.APIOPERATIONS$generate_json(
      reader_circles(circle[1], circle[2], circle[3]) + summarise(),
      normalizePath(f), options)
    pipeline <- paste(readLines(json, warn = FALSE), collapse = "\n")
    expect_true(grepl('"radius"', pipeline, fixed = TRUE))
    pipeline <- sub('"radius"', paste0('"aoi": "', aoi, '", "radius"'),
                    pipeline, fixed = TRUE)
    writeLines(pipeline, json)
    expect_equal(exec(json)$npoints, expected)
    unlink(json)
  }
})

test_that("circular queries keep their geometry through a reprojection",
{
  f <- system.file("extdata", "Topography.las", package = "lasR")
  points <- read_las(f, "xyz")

  # One circle across an edge of the file, one centred past its corner. The
  # reprojected coordinates are rounded to the centimetre, or to 1e-7 degree,
  # and in degrees a circle is not a circle any more: the stages after the
  # reprojection tell the points of the circle by the flag the reader set
  # before it, and count and write those points and no other.
  for (circle in list(c(273360, 5274500, 50), c(273650, 5274650, 60)))
  {
    expected <- sum((points$X - circle[1])^2 +
                    (points$Y - circle[2])^2 <= circle[3]^2)
    expect_gt(expected, 100)
    query <- reader_circles(circle[1], circle[2], circle[3])
    for (epsg in c(32619, 4326))
    {
      for (buffer in c(0, 20))
      {
        ans <- exec(query + transform_crs(epsg) + summarise() +
                    write_las(tempfile(fileext = ".las")), on = f,
                    buffer = buffer, progress = FALSE)
        expect_equal(ans$summary$npoints, expected)
        expect_equal(exec(summarise(), on = ans$write_las,
                          progress = FALSE)$npoints, expected)
        unlink(ans$write_las)
      }
    }
  }

  # The box of this circle reaches far outside the domain of the projection.
  # Its points are still those of the whole file.
  ans <- exec(reader_circles(273500, 5274500, 1e7) + transform_crs(32619) +
              summarise(), on = f, buffer = 20, progress = FALSE)
  expect_equal(ans$npoints, nrow(points))
})

test_that("a circle reprojected by a projection that is not conformal keeps its points",
{
  # An equal-area projection turns the circle into a slightly tilted ellipse.
  # Without a buffer the reader hands over the points of the circle and no
  # other, so summarise() must count them all. write_las() tells the buffer
  # points as soon as there is a buffer. No point of the file lies within
  # 5 mm of the edge of this circle: neither a buffer of 1 mm nor the rounding
  # of the reprojected coordinates changes the points it holds.
  f <- system.file("extdata", "Topography.las", package = "lasR")
  points <- read_las(f, "xyz")
  circle <- c(273500, 5274500, 82.13)
  distance <- sqrt((points$X - circle[1])^2 + (points$Y - circle[2])^2)
  expect_gt(min(abs(distance - circle[3])), 0.005)
  expected <- sum(distance <= circle[3])
  query <- reader_circles(circle[1], circle[2], circle[3])

  # NAD83 / Conus Albers and NAD27 / US National Atlas Equal Area. A PROJ
  # installation may not know both: one it cannot use is left out.
  tested <- 0
  for (epsg in c(5070, 9311))
  {
    usable <- try(exec(reader_circles(circle[1], circle[2], 1) +
                       transform_crs(epsg) + summarise(), on = f,
                       progress = FALSE), silent = TRUE)
    if (inherits(usable, "try-error")) next
    tested <- tested + 1

    ans <- exec(query + transform_crs(epsg) + summarise(), on = f,
                progress = FALSE)
    expect_equal(ans$npoints, expected)

    output <- exec(query + transform_crs(epsg) +
                   write_las(tempfile(fileext = ".las")), on = f,
                   buffer = 0.001, progress = FALSE)
    expect_equal(exec(summarise(), on = output, progress = FALSE)$npoints,
                 expected)
    unlink(output)
  }
  skip_if(tested == 0, "PROJ can use neither EPSG:5070 nor EPSG:9311")
})

test_that("a reprojected circular raster is masked with the requested circle",
{
  skip_if_not_installed("terra")
  f <- system.file("extdata", "Topography.las", package = "lasR")
  # A new stage for each run: both would otherwise write the same file
  pipeline <- function()
  {
    reader_circles(273360, 5274500, 50) + transform_crs(32619) +
      rasterize(2, "max")
  }

  # Without a buffer the raster holds the points of the circle and nothing
  # is masked. With one it also holds the points read around the circle, and
  # the mask removes them: both rasters cover the same cells but for a few
  # along the edge of the circle. A mask centred on the part of the circle
  # that has points would remove four cells in ten.
  core <- exec(pipeline(), on = f, progress = FALSE)
  buffered <- exec(pipeline(), on = f, buffer = 20, progress = FALSE)
  expect_equal(as.vector(terra::ext(buffered)), as.vector(terra::ext(core)))

  in_core <- !is.na(terra::values(core))
  in_buffered <- !is.na(terra::values(buffered))
  expect_gt(mean(in_buffered[in_core]), 0.95)
  expect_lt(sum(in_buffered), 1.1 * sum(in_core))
})

# The circles of the third review of this change: 30 random circles fully
# inside each of two sample files, drawn with set.seed(7) for Megaplot.las and
# then for MixedConifer.las, with the points of the files. The random numbers
# of the session are left as they were.
review_circles <- function()
{
  seed <- if (exists(".Random.seed", globalenv())) get(".Random.seed", globalenv())
  on.exit(if (is.null(seed)) rm(".Random.seed", envir = globalenv())
          else assign(".Random.seed", seed, envir = globalenv()))
  set.seed(7)

  circles <- list()
  for (file in c("Megaplot.las", "MixedConifer.las"))
  {
    f <- system.file("extdata", file, package = "lasR")
    p <- read_las(f, "xytr")
    w <- min(diff(range(p$X)), diff(range(p$Y)))
    for (i in 1:30)
    {
      r <- runif(1, 5, w / 2 - 1)
      cx <- runif(1, min(p$X) + r, max(p$X) - r)
      cy <- runif(1, min(p$Y) + r, max(p$Y) - r)
      circles[[length(circles) + 1]] <- list(file = f, points = p,
                                             circle = c(cx, cy, r))
    }
  }
  circles
}

# Runs each circle through each of the stages 'moves[[i]](circle)' and compares,
# point by point (gpstime and return number), what summarise() counts and
# write_las() writes with what they count and write without the move, and that
# with the points of the circle. Without a buffer the reader hands over the
# points of the circle and no other; with a buffer of 1 m also those around it,
# flagged as buffer points. Either way the stages must count and write the
# points of the circle, and no other. Returns, for no move and for each move,
# the number of points of the circles left out and of other points counted.
check_moved_circles <- function(circles, moves)
{
  key <- function(data) paste(data$gpstime, data$ReturnNumber)
  run <- function(pipeline, file, buffer)
  {
    ans <- exec(pipeline + summarise() + write_las(tempfile(fileext = ".las")),
                on = file, buffer = buffer, progress = FALSE)
    on.exit(unlink(ans$write_las))
    list(n = ans$summary$npoints, keys = key(read_las(ans$write_las, "tr")))
  }
  compare <- function(n, keys, ref)
  {
    c(lost = max(0, length(ref) - n) + sum(!ref %in% keys),
      extra = max(0, n - length(ref)) + sum(!keys %in% ref))
  }

  res <- matrix(0, length(moves) + 1, 2,
                dimnames = list(c("none", names(moves)), c("lost", "extra")))
  for (case in circles)
  {
    circle <- case$circle
    p <- case$points
    inside <- key(p)[(p$X - circle[1])^2 + (p$Y - circle[2])^2 <= circle[3]^2]
    query <- reader_circles(circle[1], circle[2], circle[3])
    for (buffer in c(0, 1))
    {
      ref <- run(query, case$file, buffer)
      res["none", ] <- res["none", ] + compare(ref$n, ref$keys, inside)
      for (m in names(moves))
      {
        moved <- run(query + moves[[m]](circle), case$file, buffer)
        res[m, ] <- res[m, ] + compare(moved$n, moved$keys, ref$keys)
      }
    }
  }
  res
}

test_that("a rotated circle counts the points of the requested circle and no other",
{
  # The rotated coordinates are stored rounded to the centimetre, the scale
  # factor of both files: a point of the circle within a centimetre of its
  # edge may be stored just outside the rotated circle, and a buffer point just
  # inside. The stages after the rotation tell them by the flag the reader set
  # before it, which no rounding changes, after one rotation or two in a row.
  circles <- review_circles()
  about <- function(angle, circle)
  {
    m <- diag(4)
    m[1:2, 1:2] <- matrix(c(cos(angle), sin(angle),
                            -sin(angle), cos(angle)), nrow = 2)
    m[1:2, 4] <- circle[1:2] - m[1:2, 1:2] %*% circle[1:2]
    m
  }
  rotate <- function(angles)
  {
    function(circle)
    {
      Reduce(`+`, lapply(angles, function(a) transform_with(about(a, circle))))
    }
  }

  moves <- list(rot30 = rotate(pi / 6), rot3 = rotate(0.05),
                rot30_rot3 = rotate(c(pi / 6, 0.05)))
  res <- check_moved_circles(circles, moves)
  expect_equal(res, res * 0)
})

test_that("a reprojected circle counts the points of the requested circle and no other",
{
  # NAD83 / Statistics Canada Lambert, from the NAD83 / UTM zones of both
  # files: no change of datum, nothing beyond the database of PROJ. Its grid is
  # rotated against the grids of the files, and the reprojected coordinates are
  # stored rounded to the centimetre. In degrees the circle is not a circle any
  # more and the coordinates are stored rounded to 1e-7 degree. The stages after
  # the reprojection tell the points by the flag the reader set before it.
  f <- system.file("extdata", "Megaplot.las", package = "lasR")
  usable <- try(exec(reader_circles(684876.6, 5017902, 1) + transform_crs(3347) +
                     summarise(), on = f, progress = FALSE), silent = TRUE)
  skip_if(inherits(usable, "try-error"), "PROJ cannot use EPSG:3347")

  circles <- review_circles()
  moves <- list(crs3347 = function(circle) transform_crs(3347),
                crs4326 = function(circle) transform_crs(4326))
  res <- check_moved_circles(circles, moves)
  expect_equal(res, res * 0)
})

test_that("callback() writes its edits back to the points it exposed after a move",
{
  # After a move callback() exposes the points its reader did not flag as
  # buffer points, and the edits must go back to those points. Twelve points of
  # the grid lie 3 mm outside the circle: the rotation may store them inside it,
  # they are still buffer points. Z numbers the points, the callback copies it
  # into Intensity.
  points <- expand.grid(X = 0:40 + 0.25, Y = 0:40 + 0.75)
  points$Z <- as.numeric(seq_len(nrow(points)))
  f <- exec(write_las(tempfile(fileext = ".las")), on = points,
            progress = FALSE)
  on.exit(unlink(f))

  center <- c(20.25, 20.75)
  radius <- 4.997
  inside <- (points$X - center[1])^2 + (points$Y - center[2])^2 <= radius^2
  angle <- pi / 6
  rotation <- diag(4)
  rotation[1:2, 1:2] <- matrix(c(cos(angle), sin(angle),
                                 -sin(angle), cos(angle)), nrow = 2)
  rotation[1:2, 4] <- center - rotation[1:2, 1:2] %*% center
  copy <- function(data) { data$Intensity <- as.integer(data$Z); data }

  ans <- exec(reader_circles(center[1], center[2], radius) +
              transform_with(rotation) +
              callback(copy, expose = "zi", drop_buffer = TRUE) +
              write_las(tempfile(fileext = ".las")), on = f, buffer = 1,
              progress = FALSE)
  written <- read_las(ans$write_las, "zi")
  edited <- written$Intensity != 0
  expect_equal(written$Intensity[edited], as.integer(written$Z[edited]))
  expect_setequal(written$Z[edited], points$Z[inside])
  expect_setequal(written$Z, points$Z[inside])
  unlink(ans$write_las)
})

test_that("a circle reprojected to degrees and back counts the points of the circle and no other",
{
  # transform_crs(4326) stores the coordinates rounded to 1e-7 degree, the way
  # back rounds them to the centimetre again: the storage unit changes twice.
  # Near the equator a circle in degrees is nearly a circle, so only how the
  # moved points are told decides what is counted. With or without a buffer,
  # through one reprojection or two, the stages count the points of the circle.
  # The plot of MixedConifer.las moved to UTM zone 33N, 50 km north of the
  # equator, on a 1 cm grid
  f0 <- system.file("extdata", "MixedConifer.las", package = "lasR")
  p <- read_las(f0, "xyzt")
  points <- data.frame(X = round(p$X - min(p$X) + 500000, 2),
                       Y = round(p$Y - min(p$Y) + 50000, 2),
                       Z = p$Z, gpstime = p$gpstime)
  f <- tempfile(fileext = ".las")
  exec(set_crs(32633) + write_las(f), on = points, progress = FALSE)
  on.exit(unlink(f))

  cx <- 500050
  cy <- 50050
  moves <- list(transform_crs(4326),
                transform_crs(4326) + transform_crs(32633),
                transform_crs(4326) + transform_crs(32632))

  for (r in c(10, 20, 30))
  {
    expected <- sum((points$X - cx)^2 + (points$Y - cy)^2 <= r^2)
    for (move in moves)
    {
      for (buffer in c(0, 5))
      {
        ans <- exec(reader_circles(cx, cy, r) + move + summarise(),
                    on = f, buffer = buffer, progress = FALSE)
        expect_equal(ans$npoints, expected, info = paste(r, buffer))
      }
    }
  }
})

test_that("a rotated circle reprojected to degrees keeps the points next to its edge",
{
  # A 1 cm grid around the north end of 100 circles of radius 10 m, 50 km north
  # of the equator. A rotation about the centre stores the coordinates rounded
  # to the centimetre, transform_crs(4326) then rounded to 1e-7 degree. No point
  # of the circles is left out and no other is counted, with or without buffer.
  grid <- expand.grid(i = 0:200, j = 0:30)
  points <- data.frame(X = round(500000 + grid$i * 0.01, 2),
                       Y = round(50010 - 0.25 + grid$j * 0.01, 2),
                       Z = 1, gpstime = seq_len(nrow(grid)))
  f <- tempfile(fileext = ".las")
  exec(set_crs(32633) + write_las(f), on = points, progress = FALSE)
  on.exit(unlink(f))

  about <- function(angle, cx, cy)
  {
    m <- diag(4)
    m[1:2, 1:2] <- matrix(c(cos(angle), sin(angle), -sin(angle), cos(angle)), 2)
    m[1:2, 4] <- c(cx, cy) - m[1:2, 1:2] %*% c(cx, cy)
    m
  }

  lost <- extra <- 0
  for (k in 0:99)
  {
    cx <- 500001 - 0.5 + k * 0.000257
    cy <- 50000.0003 + k * 0.000131
    r <- 10
    expected <- sum((points$X - cx)^2 + (points$Y - cy)^2 <= r^2)
    m <- load_matrix(about(0.05, cx, cy))
    for (buffer in c(0, 0.1))
    {
      ans <- exec(reader_circles(cx, cy, r) + m + transform_with(m) +
                  transform_crs(4326) + summarise(), on = f, buffer = buffer,
                  progress = FALSE)
      lost <- lost + max(0, expected - ans$summary$npoints)
      extra <- extra + max(0, ans$summary$npoints - expected)
    }
  }
  expect_equal(c(lost = lost, extra = extra), c(lost = 0, extra = 0))
})

test_that("a circle across the edge of the files keeps its points through a move",
{
  # The circles of 'partially overlapping circles keep their requested
  # geometry', on a grid stored to the metre: a rotation stores the moved
  # coordinates rounded to the metre, a shear turns the circle into an
  # ellipse. Z numbers the points.
  points <- expand.grid(X = as.numeric(0:20), Y = as.numeric(0:16))
  points$Z <- as.numeric(seq_len(nrow(points)))
  f <- exec(write_las(tempfile(fileext = ".las")), on = points,
            progress = FALSE)
  on.exit(unlink(f))

  angle <- pi / 6
  rotation <- diag(4)
  rotation[1:2, 1:2] <- matrix(c(cos(angle), sin(angle),
                                 -sin(angle), cos(angle)), nrow = 2)
  rotation[1:2, 4] <- c(100, 200)
  shear <- diag(4)
  shear[1, 2] <- 0.5

  for (circle in list(c(0, 4, 9), c(-3, 8, 7), c(18, 15, 6)))
  {
    inside <- (points$X - circle[1])^2 + (points$Y - circle[2])^2 <= circle[3]^2
    query <- reader_circles(circle[1], circle[2], circle[3])
    for (m in list(rotation, shear))
    {
      for (buffer in c(0, 3))
      {
        mat <- load_matrix(m, check = FALSE)
        ans <- exec(query + mat + transform_with(mat) + summarise() +
                    write_las(tempfile(fileext = ".las")), on = f,
                    buffer = buffer, progress = FALSE)
        expect_equal(ans$summary$npoints, sum(inside))
        expect_setequal(read_las(ans$write_las, "z")$Z, points$Z[inside])
        unlink(ans$write_las)
      }
    }
  }

  # A circle centred on a corner of Megaplot.las, through a reprojection to
  # degrees and through a rotation followed by one: the points counted and
  # written are those without the move
  mega <- system.file("extdata", "Megaplot.las", package = "lasR")
  p <- read_las(mega, "xytr")
  circle <- c(min(p$X), min(p$Y), 60)
  key <- function(data) paste(data$gpstime, data$ReturnNumber)
  rot <- diag(4)
  rot[1:2, 1:2] <- rotation[1:2, 1:2]
  rot[1:2, 4] <- circle[1:2] - rot[1:2, 1:2] %*% circle[1:2]
  query <- reader_circles(circle[1], circle[2], circle[3])
  for (buffer in c(0, 5))
  {
    ref <- exec(query + summarise() + write_las(tempfile(fileext = ".las")),
                on = mega, buffer = buffer, progress = FALSE)
    expect_equal(ref$summary$npoints,
                 sum((p$X - circle[1])^2 + (p$Y - circle[2])^2 <= circle[3]^2))
    for (move in list(transform_crs(4326), transform_with(rot) + transform_crs(4326)))
    {
      ans <- exec(query + move + summarise() + write_las(tempfile(fileext = ".las")),
                  on = mega, buffer = buffer, progress = FALSE)
      expect_equal(ans$summary$npoints, ref$summary$npoints)
      expect_setequal(key(read_las(ans$write_las, "tr")), key(read_las(ref$write_las, "tr")))
      unlink(ans$write_las)
    }
    unlink(ref$write_las)
  }
})

test_that("a point cloud held in memory keeps its buffer points through a move",
{
  # A data.frame and a point cloud loaded by read_cloud() have their own
  # readers, which flag the buffer points of a query like the readers of
  # files. After a rotation, a shear or a rotation followed by a reprojection
  # to degrees, the stages count, write and expose the points of the query.
  f <- system.file("extdata", "Megaplot.las", package = "lasR")
  las <- exec(callback(function(d) d, expose = "xyzi", no_las_update = TRUE), on = f)
  attr(las, "crs") <- exec(summarise(), on = f, noread = TRUE)$crs
  attr(las, "accuracy") <- c(0.01, 0.01, 0.01)

  circle <- c(684830, 5017880, 20)
  angle <- pi / 6
  rotation <- diag(4)
  rotation[1:2, 1:2] <- matrix(c(cos(angle), sin(angle),
                                 -sin(angle), cos(angle)), nrow = 2)
  rotation[1:2, 4] <- circle[1:2] - rotation[1:2, 1:2] %*% circle[1:2]
  shear <- diag(4)
  shear[1, 2] <- 0.5
  shear[1, 4] <- -0.5 * circle[2]

  edit <- callback(function(d) { d$Intensity <- 60000L; d }, expose = "i", drop_buffer = TRUE)
  edited <- callback(function(d) sum(d$Intensity == 60000L), expose = "i", no_las_update = TRUE)

  counts <- function(on, move = NULL)
  {
    # The stages modify a point cloud loaded by read_cloud(): each run gets its own
    input <- function() if (is.null(on)) read_cloud(f, progress = FALSE) else on

    # exec() takes no buffer for these inputs. local_maximum() asks for its 5 m
    p <- reader_circles(circle[1], circle[2], circle[3]) + local_maximum(5)
    if (!is.null(move)) p <- p + move()
    o <- tempfile(fileext = ".las")
    on.exit(unlink(o), add = TRUE)
    s <- exec(p + summarise() + write_las(o), on = input(), noread = TRUE)
    e <- exec(p + edit + edited, on = input(), noread = TRUE)
    c(summarise = s$summary$npoints, write_las = exec(summarise(), on = o)$npoints, edited = e[[length(e)]])
  }

  moves <- list(
    function() transform_with(rotation),
    function() { m <- load_matrix(shear, check = FALSE); m + transform_with(m) },
    function() transform_with(rotation) + transform_crs(4326))

  # What the same query gives on the file, without a move: the points of the
  # circle, without those of the buffer
  ref <- counts(f)
  expect_equal(unname(ref[c("write_las", "edited")]), unname(ref[c("summarise", "summarise")]))

  for (on in list(f, las, NULL))
  {
    for (move in moves)
      expect_equal(counts(on, move), ref)
  }
})

test_that("a circular raster is masked with the outline of a circle a move made something else",
{
  # A shear turns the circle into an ellipse and a reprojection to degrees
  # into something close to one: the raster is masked with the moved outline of
  # the circle, a cell being kept if its centre lies inside, and the cells fed
  # by the buffer points only are emptied. Checked as in test-transform_crs.R:
  # the move is affine at the scale of a plot, and fitted on the points it brings
  # the centres of the cells back to the CRS of the file.
  skip_if_not_installed("terra")

  f <- system.file("extdata", "Megaplot.las", package = "lasR")
  p <- read_las(f, "xy")
  expose <- callback(function(d) d, expose = "xy", no_las_update = TRUE)
  shear <- function(circle)
  {
    m <- diag(4)
    m[1, 2] <- 0.5
    m[1, 4] <- -0.5 * circle[2]
    m <- load_matrix(m, check = FALSE)
    m + transform_with(m)
  }
  rotation <- function(circle)
  {
    m <- diag(4)
    m[1:2, 1:2] <- matrix(c(cos(pi / 6), sin(pi / 6), -sin(pi / 6), cos(pi / 6)), 2)
    m[1:2, 4] <- circle[1:2] - m[1:2, 1:2] %*% circle[1:2]
    transform_with(m)
  }

  # A circle inside the file and one across its corner
  cases <- list(
    list(c(684830, 5017880, 20), function(circle) shear(circle), 1),
    list(c(684830, 5017880, 20), function(circle) rotation(circle) + transform_crs(4326), 1e-5),
    list(c(min(p$X) + 5, min(p$Y) + 5, 20), function(circle) shear(circle), 1),
    list(c(min(p$X) + 5, min(p$Y) + 5, 20), function(circle) transform_crs(4326), 1e-5))

  for (case in cases)
  {
    circle <- case[[1]]
    xc <- circle[1]
    yc <- circle[2]
    r <- circle[3]
    query <- reader_circles(xc, yc, r)
    tif <- tempfile(fileext = ".tif")
    src <- exec(query + expose, on = f, buffer = 10, progress = FALSE)
    ans <- exec(query + case[[2]](circle) + rasterize(case[[3]], "count", ofile = tif) + expose,
                on = f, buffer = 10, noread = TRUE, progress = FALSE)
    tgt <- ans$callback
    count <- terra::rast(tif)

    ox <- mean(tgt$X)
    oy <- mean(tgt$Y)
    back <- lm(cbind(src$X, src$Y) ~ I(tgt$X - ox) + I(tgt$Y - oy))
    expect_lt(max(abs(residuals(back))), 0.05)

    xy <- terra::xyFromCell(count, seq_len(terra::ncell(count)))
    xy <- cbind(1, xy[, 1] - ox, xy[, 2] - oy) %*% coef(back)
    d <- sqrt((xy[, 1] - xc)^2 + (xy[, 2] - yc)^2)
    inside <- d < r - 0.25
    outside <- d > r + 0.25

    # What the cells would hold without a mask: the points of the run, those of
    # the buffer included
    cells <- terra::cellFromXY(count, cbind(tgt$X, tgt$Y))
    n <- as.numeric(tabulate(cells[!is.na(cells)], terra::ncell(count)))
    n[n == 0] <- NA
    v <- terra::values(count)[, 1]

    expect_gt(sum(!is.na(n[outside])), 0)
    expect_true(all(is.na(v[outside])))
    expect_equal(v[inside], n[inside])
    unlink(tif)
  }
})
