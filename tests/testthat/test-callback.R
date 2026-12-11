convert_intensity_in_range = function(data, min, max)
{
  i = data$Intensity
  i = ((i - min(i)) / (max(i) - min(i))) * (max - min) + min
  i[i < min] = min
  i[i > max] = max
  data$Intensity = as.integer(i)
  w = logical(nrow(data))
  suppressWarnings(w[] <- c(TRUE, FALSE))
  data$Withheld = w
  return(data)
}

test_stop = function(data)
{
  stop("error in test_stop")
}

f = system.file("extdata", "Example.las", package="lasR")

test_that("callback creates and exposes data.frame with bbox",
{
  las = read_las(f, expose = "xyzi")

  expect_s3_class(las, "data.frame")
  expect_equal(dim(las), c(30L,4L))
  expect_equal(names(las), c("X", "Y", "Z", "Intensity"))
  expect_equal(attr(las, "bbox"), c(339002.9, 5248000.0,  339015.1, 5248001.2), tolerance = 0.01)
})

test_that("callback edits and deletes the points",
{
  read = reader_las()
  call = callback(convert_intensity_in_range, expose = "xyzi", min = 0, max = 255)
  write = write_las()
  pipeline = read + call + write
  ans = exec(pipeline, on = f)

  las = read_las(ans)

  expect_s3_class(las, "data.frame")
  expect_equal(range(las$Intensity), c(11,223))
  expect_equal(nrow(las), 15L, tolerance = 1)
})

test_that("callback cannot add an attribute not compatble with the format.",
{
  fun = function(data) { data$R = 0L ; data }
  read = reader_las()
  call = callback(fun, expose = "xyzi")
  pipeline = read + call
  expect_error(exec(pipeline, on = f), "non supported column 'R'")
})

test_that("callback fails if an attribute is of incorrect type.",
{
  skip("No longer valid")

  fun = function(data) { data$Classification = 0 ; data }
  read = reader_las()
  call = callback(fun, expose = "xyzi")
  pipeline = read + call
  expect_error(exec(pipeline, on = f), "Classification is expected to be integer")
})

test_that("callback without ouput and multiple file",
{
  f = paste0(system.file(package="lasR"), "/extdata/bcts/")
  f = list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)
  f = f[1:2]

  read = reader_las(filter = "-keep_every_nth 10")
  call = callback(function(data) { data }, expose = "xyzi", no_las_update = TRUE)
  pipeline = read + call
  ans = exec(pipeline, on = f, buffer = 50)

  expect_type(ans, "list")
  expect_length(ans, 2)
  expect_equal(attr(ans[[1]], "bbox"), c(885022.4, 629157.2, 885210.2, 629400.0), tolerance = 0.00001)
  expect_equal(attr(ans[[2]], "bbox"), c(885024.1, 629400.0, 885217.1, 629700.0), tolerance = 0.00001)
  expect_equal(range(ans[[1]]$Y)[2], 629400.0 + 50, tolerance = 1e-7)
  expect_equal(range(ans[[2]]$Y)[1], 629400.0 - 50, tolerance = 1e-7)
  expect_equal(nrow(ans[[1]]), 68205L)
  expect_equal(nrow(ans[[2]]), 93158L)
})

test_that("callback can return any object",
{
  meanz = function(data){ return(mean(data$Z)) }
  read = reader_las()
  call = callback(meanz, expose = "xyz")
  ans = exec(read+call, on = f)

  expect_equal(ans, 975.9, tolerance = 0.01)


  meanzi = function(data){ return(list(mean(data$Z), mean(data$Intensity))) }
  read = reader_las()
  call = callback(meanzi, expose = "xyzi")
  ans = exec(read+call, on = f)

  expect_equal(ans, list(975.9, 78.6), tolerance = 0.01)
})

test_that("callback can return any object with multiple files #338",
{
  f = paste0(system.file(package="lasR"), "/extdata/bcts/")
  f = list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)
  f = f[1:2]

  meanz = function(data){ return(mean(data$Z)) }
  read = reader_las()
  call = callback(meanz, expose = "xyz")
  ans = exec(read+call, on = f)

  expect_equal(ans, list(332.58, 335.15), tolerance = 0.01)


  meanzi = function(data){ return(list(mean(data$Z), mean(data$Intensity))) }
  read = reader_las()
  call = callback(meanzi, expose = "xyzi")
  ans = exec(read+call, on = f)

  expect_equal(ans, list(list(332.58, 38.23), list(335.15, 30.17)), tolerance = 0.01)
})

test_that("callback works if all the points are not exposed",
{
  f = system.file("extdata", "Megaplot.las", package="lasR")

  load = function(data) { return(data) }
  call1 = callback(load, no_las_update = TRUE)
  call2 = callback(load, no_las_update = TRUE, drop_buffer = TRUE)

  x = 684850
  y = 5017900
  r = 10
  read = reader_las_circles(xc = x, yc = y, r = r)
  pipeline = read + call1 + call2

  ans = exec(pipeline, on = f, buffer = 10)
  las1 = ans[[1]]
  las2 = ans[[2]]

  expect_s3_class(las1, "data.frame")
  expect_s3_class(las2, "data.frame")
  expect_equal(dim(las1), c(2151L, 3L))
  expect_equal(dim(las2), c(579, 3L))
  expect_equal(diff(range(las1$X)), 40, tolerance = 1)
  expect_equal(diff(range(las2$X)), 20, tolerance = 1)
})

f = system.file("extdata", "extra_byte.las", package="lasR")

test_that("callback exposes extrabytes",
{
  las = read_las(f, expose = "xyz01")

  expect_equal(range(las$Amplitude), c(0.58, 16.04))
  expect_equal(range(las$`Pulse width`), c(4.0, 8.4))
})

test_that("callback exposes everything",
{
  las = read_las(f, expose = "*")

  expect_equal(dim(las), c(62, 19))
})

test_that("callback coverage",
{
  # shuffle the data
  fun = function(data) { data[sample(1:nrow(data)), ] }
  read = reader_las()
  call = callback(fun, expose = "*")

  expect_error(exec(read+call, on = f), NA)
})

test_that("callback fails nicely",
{
  read = reader_las()
  call = callback(test_stop, expose = "xyzi")
  write = write_las()
  pipeline = read + call + write
  expect_error(exec(pipeline, on = f), "error in test_stop")

  call = callback(unname, expose = "xyzi")
  pipeline = read + call
  expect_error(exec(pipeline, on = f), "the data.frame has no names")
})

test_that("callback works with many args",
{
  fun = function(data,a,b,c,d,e,f) { return(a+b+c+d+e+f) }
  read = reader_las()
  call = callback(fun = fun, expose = "xyzi", a = 0, b = 1, c = 2, d = 3, e = 4, f = 5)
  pipeline = read + call
  ans = exec(pipeline, on = f)
  expect_equal(ans, 15)
})

test_that("callback works with default args",
{
  f = system.file("extdata", "Example.las", package="lasR")
  fun = function(data, multiplier = 2) { return(mean(data$Z) * multiplier) }
  read = reader_las()
  call = callback(fun = fun, expose = "xyz")
  pipeline = read + call
  ans = exec(pipeline, on = f)
  expect_equal(ans, 1951.8, tolerance = 0.01)
})

test_that("callback writes its edits back to the points it exposed",
{
  # With drop_buffer = TRUE the data.frame holds the points that are not flagged as buffer, and its
  # rows must go back to those very points. Each point gets a value made from its own X, so a row
  # written to another point shows.
  f <- system.file("extdata", "Megaplot.las", package = "lasR")

  signature <- function(d) as.integer(round(d$X * 100) %% 50000)
  read <- reader_circles(684850, 5017900, 20)
  edit <- callback(function(d) { d$Intensity <- signature(d); d }, expose = "xi", drop_buffer = TRUE)
  expose <- callback(function(d) d, expose = "xib", no_las_update = TRUE)

  # The points of the circle are edited, those of its buffer are left alone
  before <- exec(read + expose, on = f, buffer = 10)
  after <- exec(read + edit + expose, on = f, buffer = 10)
  buffer <- before$Buffer == 1L

  expect_gt(sum(buffer), 0)
  expect_gt(sum(!buffer), 0)
  expect_equal(after$Buffer, before$Buffer)
  expect_equal(after$Intensity[!buffer], signature(after)[!buffer])
  expect_equal(after$Intensity[buffer], before$Intensity[buffer])

  # A callback cannot take the flag off the buffer points: its Buffer column can flag more points as
  # buffer, it cannot turn a buffer point into a point of the chunk. With or without a stage that
  # moves the points, for callback() as for summarise() and write_las(), they are not exposed, they
  # keep their flag, and the rows of the others go back to their own points
  unflag <- callback(function(d) { d$Buffer <- 0L; d }, expose = "b")
  after <- exec(read + unflag + edit + expose, on = f, buffer = 10)

  expect_equal(nrow(after), nrow(before))
  expect_equal(after$Buffer, before$Buffer)
  expect_equal(after$Intensity[!buffer], signature(after)[!buffer])
  expect_equal(after$Intensity[buffer], before$Intensity[buffer])

  shift <- diag(4)
  shift[1:2, 4] <- c(1000, -2000)
  moved <- exec(read + transform_with(shift) + unflag + edit + expose, on = f, buffer = 10)$callback

  expect_equal(nrow(moved), nrow(before))
  expect_equal(moved$Buffer, before$Buffer)
  expect_equal(moved$Intensity[!buffer], signature(moved)[!buffer])
  expect_equal(moved$Intensity[buffer], before$Intensity[buffer])

  # A flag set by a callback counts in both cases
  flag <- callback(function(d) { d$Buffer <- 1L; d }, expose = "b")
  expect_equal(exec(read + flag + summarise(), on = f, buffer = 10)$npoints, 0)
  expect_equal(exec(read + transform_with(shift) + flag + summarise(), on = f, buffer = 10)$summary$npoints, 0)
})

test_that("callback keeps its results when R collects garbage during the run",
{
  # exec() processes the files with a copy of the pipeline, then appends the results of the copy to
  # the list of the stage it was copied from. The copy used to release that list: a collection
  # during the run freed it, R gave its memory to another object, and the run failed or returned
  # wrong values. The error was raised inside a critical section of exec() and its lock stayed held:
  # the next exec() of the session hung. A child R process runs the pipelines, so that a hang fails
  # this test after a minute instead of stalling the suite.
  skip_on_cran()

  lib <- dirname(find.package("lasR"))
  skip_if_not(file.exists(file.path(lib, "lasR", "Meta", "package.rds")), "lasR is not installed")

  f <- list.files(system.file("extdata", "bcts", package = "lasR"), pattern = "(?i)\\.la(s|z)$", full.names = TRUE)[1:2]
  script <- tempfile(fileext = ".R")
  out <- tempfile(fileext = ".rds")
  on.exit(unlink(c(script, out)), add = TRUE)

  writeLines(c(
    sprintf(".libPaths(c(%s, .libPaths()))", deparse(lib)),
    "suppressMessages(library(lasR))",
    sprintf("f <- %s", paste(deparse(f), collapse = "")),
    "# A collection, then enough allocations to give the memory it freed to other objects",
    "collect <- function(data) { gc(); invisible(lapply(1:3e5, function(i) i)); mean(data$Z) }",
    "run <- function(fun) tryCatch(exec(reader_las() + callback(fun, expose = 'xyz'), on = f, progress = FALSE), error = conditionMessage)",
    "ans <- list(run(collect), run(collect), run(function(data) mean(data$Z)))",
    sprintf("saveRDS(ans, %s)", deparse(out))), script)

  rscript <- file.path(R.home("bin"), "Rscript")
  status <- suppressWarnings(system2(rscript, c("--vanilla", shQuote(script)), stdout = FALSE, stderr = FALSE, timeout = 60))

  expect_equal(status, 0L) # 124: the child hung and was killed
  expect_true(file.exists(out))
  skip_if_not(file.exists(out))
  for (ans in readRDS(out))
    expect_equal(ans, list(332.58, 335.15), tolerance = 0.01)
})

test_that("callback lets R free its results once they are no longer used",
{
  # The copy of the pipeline that processed the file kept its list of results preserved forever,
  # with every object the function returned
  f <- system.file("extdata", "Example.las", package = "lasR")

  freed <- FALSE
  fun <- function(data)
  {
    result <- new.env()
    reg.finalizer(result, function(e) freed <<- TRUE)
    result
  }

  ans <- exec(reader_las() + callback(fun, expose = "xyz"), on = f)
  expect_true(is.environment(ans))

  rm(ans)
  gc()
  expect_true(freed)
})

test_that("callback gives the function the names of the columns when R collects at every allocation",
{
  # The names were set on the data.frame after allocations that could collect them: the function got
  # another object as names (the bbox) or the run failed ("'names' attribute [4] must be the same
  # length as the vector [3]"). gctorture() makes R collect at every allocation: tiny input only
  skip_on_cran()

  f <- system.file("extdata", "Example.las", package = "lasR")
  p <- reader_las() + callback(function(d) names(d), expose = "xyz")

  # A first run without gctorture(): the first exec() of a session loads packages, which takes
  # minutes when R collects at every allocation
  expect_equal(exec(p, on = f, progress = FALSE), c("X", "Y", "Z"))

  on.exit(gctorture(FALSE), add = TRUE)
  gctorture(TRUE)
  ans <- tryCatch(exec(p, on = f, progress = FALSE), error = conditionMessage)
  gctorture(FALSE)

  expect_equal(ans, c("X", "Y", "Z"))
})
