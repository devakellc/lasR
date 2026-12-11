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
  # and what the stages rebuild from the moved region is a circle. It has to
  # hold the ellipse: its radius is the semi-major axis of the ellipse, the
  # radius times the largest singular value of the matrix, and half the width
  # of the box of the ellipse is shorter than that. Z numbers the points.
  # Every point is more than 5 cm away from the edge of the circle: the moved
  # coordinates are rounded to the centimetre.
  points <- expand.grid(X = 0:40 + 0.25, Y = 0:40 + 0.75)
  points$Z <- as.numeric(seq_len(nrow(points)))
  f <- exec(write_las(tempfile(fileext = ".las")), on = points,
            progress = FALSE)
  on.exit(unlink(f))
  center <- c(20, 20)
  radius <- 7.65
  dx <- points$X - center[1]
  dy <- points$Y - center[2]
  inside <- dx^2 + dy^2 <= radius^2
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
    # What the stages downstream take for the circle: the points within the
    # semi-major axis of the moved centre and within the height of the
    # ellipse, here with 2 cm for the rounding.
    linear <- m[1:2, 1:2]
    moved_x <- linear[1, 1] * dx + linear[1, 2] * dy
    moved_y <- linear[2, 1] * dx + linear[2, 2] * dy
    reach <- radius * svd(linear)$d[1] + 0.02
    height <- radius * sqrt(sum(linear[2, ]^2)) + 0.02
    covered <- moved_x^2 + moved_y^2 <= reach^2 & abs(moved_y) <= height

    for (input in list(points, f))
    {
      for (buffer in c(0, 0.01, 6))
      {
        mat <- load_matrix(m, check = FALSE)
        ans <- exec(query + mat + transform_with(mat) + summarise() +
                    write_las(tempfile(fileext = ".las")), on = input,
                    buffer = buffer, progress = FALSE)
        written <- read_las(ans$write_las, "xyz")

        # No point of the circle is taken for a buffer point
        expect_true(all(points$Z[inside] %in% round(written$Z)))
        if (buffer < 1)
        {
          # Nothing but the circle was read
          expect_equal(ans$summary$npoints, sum(inside))
          expect_equal(nrow(written), sum(inside))
        }
        else
        {
          # The points read around the ellipse, inside the circle that holds
          # it, are counted with it. No other point is.
          expect_gte(ans$summary$npoints, sum(inside))
          expect_lte(ans$summary$npoints, sum(covered))
        }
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

  # The reprojected coordinates are rounded to the centimetre, or to 1e-7
  # degree: the few points that sit on the edge of a circle may change side.
  for (circle in list(c(273360, 5274500, 50), c(273650, 5274650, 60)))
  {
    expected <- sum((points$X - circle[1])^2 +
                    (points$Y - circle[2])^2 <= circle[3]^2)
    expect_gt(expected, 100)
    query <- reader_circles(circle[1], circle[2], circle[3])
    for (buffer in c(0, 20))
    {
      ans <- exec(query + transform_crs(32619) + summarise() +
                  write_las(tempfile(fileext = ".las")), on = f,
                  buffer = buffer, progress = FALSE)
      expect_lt(abs(ans$summary$npoints - expected), 10)
      expect_lt(abs(exec(summarise(), on = ans$write_las,
                         progress = FALSE)$npoints - expected), 10)
      unlink(ans$write_las)
    }

    # In degrees a circle is not a circle any more and a buffer is not a
    # distance: only the points of the circle itself are checked.
    ans <- exec(query + transform_crs(4326) + summarise(), on = f,
                progress = FALSE)
    expect_lt(abs(ans$npoints - expected), 10)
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

# Moves each circle with the stage 'move(circle)' and compares, point by point
# (gpstime and return number), the points of the circle with those the stages
# downstream count. Without a buffer the reader hands over the points of the
# circle and no other, and summarise() must count them all. With a buffer of
# 1 m, write_las() must write every point of the circle and no point further
# than 'reach' outside it. Returns the number of points of the circles that
# were left out and of points counted from further than 'reach'.
check_moved_circles <- function(circles, move, reach)
{
  key <- function(data) paste(data$gpstime, data$ReturnNumber)
  lost <- far <- 0
  for (case in circles)
  {
    circle <- case$circle
    p <- case$points
    distance <- sqrt((p$X - circle[1])^2 + (p$Y - circle[2])^2)
    inside <- key(p)[distance <= circle[3]]
    near <- key(p)[distance <= circle[3] + reach]
    query <- reader_circles(circle[1], circle[2], circle[3])

    ans <- exec(query + move(circle) + summarise(), on = case$file,
                progress = FALSE)
    if (!is.null(ans$summary)) ans <- ans$summary
    lost <- lost + length(inside) - ans$npoints

    ans <- exec(query + move(circle) + summarise() +
                write_las(tempfile(fileext = ".las")), on = case$file,
                buffer = 1, progress = FALSE)
    counted <- key(read_las(ans$write_las, "tr"))
    expect_equal(ans$summary$npoints, length(counted))
    lost <- lost + sum(!inside %in% counted)
    far <- far + sum(!counted %in% near)
    unlink(ans$write_las)
  }
  c(lost = lost, far = far)
}

test_that("a rotated circle keeps the points stored next to the edge of its image",
{
  # The rotated coordinates are stored rounded to the centimetre, the scale
  # factor of both files: a point of the circle within a centimetre of its
  # edge may be stored just outside the rotated circle. It is still a point of
  # the circle. The stages downstream count with the circle what is stored
  # within half a centimetre of it on each axis, so a point is counted only if
  # it lies within hypot(1 cm, 1 cm) of the circle. Two rotations in a row
  # round twice, and the first rounding is moved by the second rotation: the
  # margin and the bound add up.
  circles <- review_circles()
  about <- function(angle, circle)
  {
    m <- diag(4)
    m[1:2, 1:2] <- matrix(c(cos(angle), sin(angle),
                            -sin(angle), cos(angle)), nrow = 2)
    m[1:2, 4] <- circle[1:2] - m[1:2, 1:2] %*% circle[1:2]
    m
  }

  for (angles in list(pi / 6, 0.05, c(pi / 6, 0.05)))
  {
    move <- function(circle)
    {
      Reduce(`+`, lapply(angles, function(a) transform_with(about(a, circle))))
    }
    reach <- length(angles) * sqrt(2) * 0.01 + 1e-6
    expect_equal(check_moved_circles(circles, move, reach),
                 c(lost = 0, far = 0),
                 info = paste("angles", paste(angles, collapse = " ")))
  }
})

test_that("a reprojected circle keeps the points stored next to the edge of its image",
{
  # NAD83 / Statistics Canada Lambert, from the NAD83 / UTM zones of both
  # files: no change of datum, nothing beyond the database of PROJ. Its grid is
  # rotated against the grids of the files, and the reprojected coordinates are
  # stored rounded to the centimetre. The projection is conformal: the circle
  # stays a circle, and the bound of the rotation holds within a few
  # millimetres for its scale factor and its curvature over the circles.
  f <- system.file("extdata", "Megaplot.las", package = "lasR")
  usable <- try(exec(reader_circles(684876.6, 5017902, 1) + transform_crs(3347) +
                     summarise(), on = f, progress = FALSE), silent = TRUE)
  skip_if(inherits(usable, "try-error"), "PROJ cannot use EPSG:3347")

  circles <- review_circles()
  move <- function(circle) transform_crs(3347)
  expect_equal(check_moved_circles(circles, move, 0.02), c(lost = 0, far = 0))
})

test_that("callback() writes its edits back to the points it exposed after a move",
{
  # After a move the stages count with a circle the buffer points stored
  # within half a storage unit of it, where callback() exposes the points its
  # reader did not flag as buffer points. The edits must go back to those
  # points. Z numbers the points, the callback copies it into Intensity.
  points <- expand.grid(X = 0:40 + 0.25, Y = 0:40 + 0.75)
  points$Z <- as.numeric(seq_len(nrow(points)))
  f <- exec(write_las(tempfile(fileext = ".las")), on = points,
            progress = FALSE)
  on.exit(unlink(f))

  # Twelve points lie 5 m away from the centre, 3 mm outside the circle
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
  unlink(ans$write_las)
})
