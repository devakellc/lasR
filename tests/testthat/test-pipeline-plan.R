plan_fixture <- function(name = "Example.las")
{
  system.file("extdata", name, package = "lasR", mustWork = TRUE)
}

plan_directory <- function()
{
  path <- tempfile("lasr-plan-")
  dir.create(path)
  path
}

plan_diagnostics <- function(report, code = NULL, severity = NULL)
{
  Filter(function(x) {
    (is.null(code) || identical(x$code, code)) &&
      (is.null(severity) || identical(x$severity, severity))
  }, report$diagnostics)
}

expect_plan_error <- function(report, code)
{
  expect_identical(report$status, "invalid")
  expect_false(report$valid)
  expect_gt(length(plan_diagnostics(report, code, "error")), 0L)
}

# The plan of the configuration execution receives, with options the R API of this version cannot
# set or with other values than the ones it writes: `processing` and `catalog` are JSON members
# put in the processing options and in the build_catalog stage
plan_configuration <- function(pipeline, on, processing = "", catalog = "")
{
  path <- lasR:::.APIOPERATIONS$generate_json(pipeline, on, lasR:::parse_options(on, list()))
  on.exit(unlink(path), add = TRUE)
  json <- readLines(path, warn = FALSE)
  # An option given here replaces the one this version wrote, which would otherwise come last
  given <- paste(processing, catalog)
  for (key in unlist(regmatches(given, gregexpr('"[a-z_]+"(?=\\s*:)', given, perl = TRUE))))
    json <- json[!grepl(paste0("^\\s*", key, '\\s*:\\s*(true|false|null|[-0-9.e+]+|"[^"]*"),?\\s*$'), json)]
  json <- paste(json, collapse = "\n")
  json <- sub('("processing"\\s*:\\s*\\{)', paste0("\\1", processing), json)
  json <- sub('(\\{)(\\s*"algoname"\\s*:\\s*"build_catalog")', paste0("\\1", catalog, "\\2"), json)
  lasR:::.APITEST$plan_json(json)
}

test_that("plans expose checked stages, inputs, chunks and processing settings",
{
  pipeline <- summarise(metrics = c("z_max", "i_mean", "count"))
  # The strategy of setup.R would win over the ncores argument (see with_strategy()): under
  # concurrent_files(2) the one chunk of the file is read with two concurrent points, which the
  # LAS reader decodes with
  report <- with_strategy(sequential(), pipeline_plan(pipeline, on = plan_fixture(), ncores = sequential()))

  expect_s3_class(report, "lasr_pipeline_plan")
  expect_equal(report$schema_version, 1)
  expect_identical(report$status, "valid")
  expect_true(report$valid)
  expect_identical(report$scope, "inputs")
  expect_type(report$inputs, "list")
  expect_length(report$inputs, 1L)
  expect_type(report$stages, "list")
  expect_type(report$outputs, "list")
  expect_length(report$chunks, 1L)
  expect_equal(report$chunks[[1]]$index, 1)
  expect_equal(report$chunks[[1]]$id, 0)
  expect_true(report$chunks[[1]]$process)
  expect_false(report$chunks[[1]]$empty)
  expect_length(report$chunks[[1]]$bounds, 4L)
  expect_true(all(c("requested", "effective") %in% names(report$processing)))
  for (settings in report$processing[c("requested", "effective")])
  {
    expect_true(all(c("buffer", "chunk", "strategy", "ncores",
                      "concurrent_files", "concurrent_points") %in% names(settings)))
  }
  expect_equal(report$processing$effective$concurrent_files, 1)
  expect_equal(report$processing$effective$concurrent_points, 1)
  expect_equal(with_strategy(sequential(), validate_pipeline(pipeline, on = plan_fixture(),
                                                             ncores = sequential())), report)
})

test_that("planning without inputs is incomplete and leaves the pipeline unchanged",
{
  pipeline <- summarise(metrics = "z_max")
  before <- capture.output(print(pipeline))
  first <- pipeline_plan(pipeline)
  second <- pipeline_plan(pipeline)

  expect_identical(first$status, "incomplete")
  expect_null(first$valid)
  expect_identical(first$scope, "pipeline")
  expect_null(first$chunks)
  expect_gt(length(plan_diagnostics(first, "missing_inputs", "deferred")), 0L)
  expect_equal(first, second)
  expect_identical(capture.output(print(pipeline)), before)
  expect_identical(validate_pipeline(pipeline, stop_on_error = TRUE)$status,
                   "incomplete")
})

test_that("missing metric, filter and edit attributes are diagnosed",
{
  pipelines <- list(
    summarise(metrics = "HAG_mean"),
    reader(filter = "HAG > 0") + summarise(),
    edit_attribute(attribute = "HAG", value = 1),
    rasterize(1, "HAG_mean")
  )
  for (pipeline in pipelines)
  {
    report <- pipeline_plan(pipeline, on = plan_fixture())
    expect_plan_error(report, "missing_attribute")
    diagnostics <- plan_diagnostics(report, "missing_attribute", "error")
    expect_true(any(vapply(diagnostics, function(x) identical(x$attribute, "HAG"),
                           logical(1))))
  }
  expect_error(validate_pipeline(pipelines[[1]], on = plan_fixture(),
                                 stop_on_error = TRUE), "HAG")
})

test_that("attribute availability follows add, use, remove and keep order",
{
  add <- add_extrabytes("double", "HAG", "Height above ground")
  use <- edit_attribute(attribute = "HAG", value = 7) +
    summarise(metrics = "HAG_mean")

  expect_true(pipeline_plan(add + use, on = plan_fixture())$valid)
  expect_plan_error(pipeline_plan(use + add, on = plan_fixture()),
                    "missing_attribute")
  expect_plan_error(pipeline_plan(add + remove_attribute("HAG") + use,
                                  on = plan_fixture()), "missing_attribute")
  expect_plan_error(pipeline_plan(keep_attributes("Intensity") +
                                  summarise(metrics = "Classification_sum"),
                                  on = plan_fixture()), "missing_attribute")
  expect_true(pipeline_plan(keep_attributes("Intensity") +
                            summarise(metrics = "z_max"), on = plan_fixture())$valid)
  expect_plan_error(pipeline_plan(remove_attribute("Withheld") +
                                  summarise(metrics = "Synthetic_sum"),
                                  on = plan_fixture()), "missing_attribute")
  expect_true(pipeline_plan(geometry_features(k = 3, features = "n") +
                            summarise(metrics = "normalZ_mean"),
                            on = plan_fixture())$valid)
  expect_plan_error(pipeline_plan(geometry_features(k = 3, features = "a") +
                                  summarise(metrics = "normalZ_mean"),
                                  on = plan_fixture()), "missing_attribute")
})

test_that("buffer adjustments are reported and incompatible PCD output is rejected",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  report <- pipeline_plan(triangulate() + write_las(file.path(directory, "*.las")),
                          on = plan_fixture(), buffer = 0, ncores = sequential())
  expect_true(report$valid)
  expect_equal(report$processing$requested$buffer, 0)
  expect_equal(report$processing$effective$buffer, 20)
  expect_equal(report$chunks[[1]]$buffer, 20)

  report <- pipeline_plan(triangulate() + write_pcd(file.path(directory, "*.pcd")),
                          on = plan_fixture(), buffer = 0)
  expect_plan_error(report, "pcd_buffer")
  expect_length(list.files(directory, all.files = TRUE, no.. = TRUE), 0L)
})

test_that("planning never creates or truncates writer, index or profile files",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  input <- file.path(directory, "input.las")
  expect_true(file.copy(plan_fixture(), input))
  existing <- file.path(directory, "existing.tif")
  writeBin(charToRaw("preserve this file"), existing)
  before <- tools::md5sum(c(input, existing))
  contents <- list.files(directory, all.files = TRUE, recursive = TRUE)
  pipeline <- rasterize(1, "max", ofile = existing) +
    local_maximum(3, ofile = file.path(directory, "tops.gpkg")) +
    write_las(file.path(directory, "result_*.las")) +
    write_lax() + write_vpc(file.path(directory, "catalog.vpc"))

  report <- pipeline_plan(pipeline, on = input,
                          profile_file = file.path(directory, "profile.json"),
                          log_file = file.path(directory, "log.json"),
                          progress_file = file.path(directory, "progress.txt"))
  expect_true(report$valid)
  expect_gt(length(plan_diagnostics(report, "output_exists", "warning")), 0L)
  expect_identical(tools::md5sum(c(input, existing)), before)
  expect_identical(list.files(directory, all.files = TRUE, recursive = TRUE), contents)
})

test_that("planning invokes neither callbacks nor custom raster expressions",
{
  called <- 0L
  fun <- function(data) { called <<- called + 1L; stop("callback executed") }
  pipeline <- callback(fun, no_las_update = TRUE) + summarise(metrics = "z_max")
  report <- pipeline_plan(pipeline, on = plan_fixture())
  expect_equal(called, 0L)
  expect_identical(report$status, "incomplete")
  expect_null(report$valid)
  expect_gt(length(plan_diagnostics(report, severity = "deferred")), 0L)

  # Construction evaluates an expression to infer its output width. Planning
  # must not evaluate it again after the stage has been constructed.
  metric <- function(x) { called <<- called + 1L; mean(x) }
  pipeline <- rasterize(1, metric(Z))
  called <- 0L
  report <- pipeline_plan(pipeline, on = plan_fixture())
  expect_equal(called, 0L)
  expect_identical(report$status, "incomplete")
})

test_that("PCD planning leaves the input directory free of bbox sidecars",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  input <- file.path(directory, "points.pcd")
  writeLines(c("VERSION .7", "FIELDS x y z", "SIZE 4 4 4", "TYPE F F F",
               "COUNT 1 1 1", "WIDTH 3", "HEIGHT 1", "VIEWPOINT 0 0 0 1 0 0 0",
               "POINTS 3", "DATA ascii", "0 0 1", "1 0 2", "0 1 3"), input)
  before <- tools::md5sum(input)
  report <- pipeline_plan(summarise(metrics = "z_max"), on = input)
  expect_true(report$status %in% c("valid", "incomplete"))
  expect_identical(list.files(directory), "points.pcd")
  expect_identical(tools::md5sum(input), before)
})

test_that("output collisions use normalized paths and protect input files",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  output <- file.path(directory, "shared.las")
  pipeline <- write_las(output) + write_las(file.path(directory, ".", "shared.las"))
  expect_plan_error(pipeline_plan(pipeline, on = plan_fixture()), "output_collision")
  before <- tools::md5sum(plan_fixture())
  expect_plan_error(pipeline_plan(write_las(plan_fixture()), on = plan_fixture()),
                    "output_overwrites_input")
  expect_identical(tools::md5sum(plan_fixture()), before)
  expect_false(file.exists(output))
  report <- pipeline_plan(hulls(ofile = file.path(directory, "tops.shp")),
                          on = plan_fixture(),
                          log_file = file.path(directory, "tops.dbf"))
  expect_plan_error(report, "output_collision")
  expect_length(list.files(directory, all.files = TRUE, no.. = TRUE), 0L)
})

test_that("raster local maxima use the raster schema without changing the cloud schema",
{
  raster <- rasterize(1, "max", ofile = "")
  invalid <- raster + local_maximum_raster(raster, 3,
                                          filter = "Classification == 2", ofile = "")
  expect_plan_error(pipeline_plan(invalid, on = plan_fixture()), "missing_attribute")
  valid <- raster + local_maximum_raster(raster, 3, filter = "Z > 0", ofile = "") +
    summarise(metrics = "Classification_sum")
  expect_true(pipeline_plan(valid, on = plan_fixture())$valid)
})

test_that("duplicate tile stems collide while one merged writer is allowed",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  paths <- file.path(directory, c("a", "b"))
  for (path in paths) dir.create(path)
  inputs <- file.path(paths, "tile.las")
  for (input in inputs) expect_true(file.copy(plan_fixture(), input))
  expect_plan_error(pipeline_plan(write_las(file.path(directory, "*.las")), on = inputs),
                    "output_collision")
  merged <- pipeline_plan(write_las(file.path(directory, "merged.las")), on = inputs)
  expect_true(merged$valid)
  expect_length(merged$chunks, 2L)
  expect_length(plan_diagnostics(merged, "output_collision"), 0L)
})

test_that("known bad processing options and missing output parents return reports",
{
  invalid <- list(buffer = c(-1, NA_real_, NaN, Inf), chunk = Inf)
  for (name in names(invalid))
  {
    for (value in invalid[[name]])
    {
      options <- setNames(list(value), name)
      report <- pipeline_plan(summarise(), on = plan_fixture(), with = options)
      expect_identical(report$status, "invalid")
      expect_false(report$valid)
      expect_gt(length(plan_diagnostics(report, severity = "error")), 0L)
      expect_identical(validate_pipeline(summarise(), on = plan_fixture(),
                                         with = options)$status, "invalid")
    }
  }
  # Execution ignores a chunk size that is not positive, as it always has: the plan of such a run is
  # the plan of the run without one
  unchunked <- pipeline_plan(summarise(), on = plan_fixture())
  for (value in c(-1, NA_real_, NaN))
  {
    expect_equal(pipeline_plan(summarise(), on = plan_fixture(), chunk = value), unchunked)
    expect_equal(exec(summarise(), on = plan_fixture(), chunk = value)$npoints, 30)
  }
  expect_identical(pipeline_plan(rasterize(0, "max"), on = plan_fixture())$status,
                   "invalid")
  for (pipeline in list(summarise(zwbin = 0), summarise(iwbin = 0),
                        classify_with_csf(cloth_resolution = 0)))
  {
    expect_identical(pipeline_plan(pipeline, on = plan_fixture())$status, "invalid")
  }
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  output <- file.path(directory, "missing", "output.las")
  report <- pipeline_plan(write_las(output), on = plan_fixture())
  expect_identical(report$status, "invalid")
  expect_false(dir.exists(dirname(output)))
  report <- pipeline_plan(rasterize(1, "max", ofile = file.path(directory, "output.png")),
                          on = plan_fixture())
  expect_identical(report$status, "invalid")
  expect_false(file.exists(file.path(directory, "output.png")))
})

test_that("excessively fine chunk grids are deferred without allocating them",
{
  report <- pipeline_plan(summarise(), on = plan_fixture(), chunk = 0.0001)
  expect_identical(report$status, "incomplete")
  expect_null(report$valid)
  expect_null(report$chunks)
  expect_gt(length(plan_diagnostics(report, "plan_limit", "deferred")), 0L)
})

test_that("finite parameters that overflow buffers or query geometry are invalid",
{
  pipeline <- classify_with_csf(cloth_resolution = 1e308)
  expect_identical(pipeline_plan(pipeline, on = plan_fixture())$status, "invalid")
  expect_identical(pipeline_plan(pipeline)$status, "invalid")
  circle <- reader_circles(1e308, 1e308, 1e308) + summarise()
  expect_identical(pipeline_plan(circle, on = plan_fixture())$status, "invalid")
  rectangle <- reader_rectangles(1e308, 1e308, 1.1e308, 1.1e308) + summarise()
  expect_identical(pipeline_plan(rectangle, on = plan_fixture())$status, "invalid")
})

test_that("a data.frame ignores a chunk size and regular plans preserve the input",
{
  points <- expand.grid(X = seq(0.5, 7.5, by = 1), Y = seq(0.5, 7.5, by = 1))
  points$Z <- rep(1, nrow(points))
  before <- points
  pipeline <- summarise(metrics = "count")
  chunked_report <- pipeline_plan(pipeline, on = points, buffer = 25, chunk = 2,
                                  ncores = sequential())
  expect_false(identical(chunked_report$status, "invalid"))
  expect_length(plan_diagnostics(chunked_report, "chunk_ignored", "warning"), 1L)
  expect_equal(chunked_report$processing$requested$chunk, 2)
  expect_equal(chunked_report$processing$effective$chunk, 0)
  expect_length(chunked_report$chunks, 1L)
  chunked <- exec(pipeline, on = points, buffer = 25, chunk = 2, ncores = sequential())
  report <- pipeline_plan(pipeline, on = points, buffer = 25,
                          ncores = sequential())
  expect_false(identical(report$status, "invalid"))
  expect_identical(chunked_report$status, report$status)
  expect_length(plan_diagnostics(report, "chunk_ignored"), 0L)
  expect_equal(report$processing$requested$buffer, 25)
  expect_equal(report$processing$effective$buffer, 25)
  expect_equal(report$processing$effective$chunk, 0)
  expect_length(report$chunks, 1L)
  expect_equal(report$chunks[[1]]$buffer, 0)
  expect_identical(points, before)
  result <- exec(pipeline, on = points, buffer = 25,
                 ncores = sequential())
  expect_equal(sum(result$metrics$count), nrow(points))
  expect_equal(chunked, result)
  expect_identical(points, before)
})

test_that("an in-memory cloud ignores a chunk size and is left unchanged",
{
  cloud <- read_cloud(plan_fixture(), progress = FALSE)
  pipeline <- summarise(metrics = c("count", "z_max"))
  before <- exec(pipeline, on = cloud, ncores = sequential())
  report <- pipeline_plan(pipeline, on = cloud, chunk = 2)
  expect_identical(report$status, "valid")
  expect_true(report$valid)
  expect_length(plan_diagnostics(report, "chunk_ignored", "warning"), 1L)
  expect_equal(report$processing$effective$chunk, 0)
  expect_equal(exec(pipeline, on = cloud, chunk = 2, ncores = sequential()), before)
  buffered <- pipeline_plan(pipeline, on = cloud, buffer = 25)
  expect_true(buffered$valid)
  expect_equal(buffered$processing$effective$buffer, 25)
  expect_equal(exec(pipeline, on = cloud, ncores = sequential()), before)
})

test_that("an in-memory point cloud read by several queries plans as it runs",
{
  # read_cloud() serves every query of a reader, like a file: the plan is valid with one chunk per query
  # when no stage changes the points. A data.frame or a lidR LAS is read as a single chunk (execution
  # returns the first query only), so several queries stay an error for them
  f <- system.file("extdata", "Topography.las", package = "lasR")
  cloud <- read_cloud(f, progress = FALSE)
  pipeline <- reader_circles(c(273400, 273500), c(5274400, 5274500), 20) + summarise()
  on_file <- exec(pipeline, on = f, ncores = sequential())
  on_cloud <- exec(pipeline, on = cloud, ncores = sequential())
  expect_equal(on_cloud$npoints, on_file$npoints)
  expect_equal(on_file$npoints, 2042)

  report <- pipeline_plan(pipeline, on = cloud)
  expect_identical(report$status, "valid")
  expect_length(report$chunks, 2L)
  expect_length(plan_diagnostics(report, "unsupported_chunking"), 0L)
  expect_identical(pipeline_plan(pipeline, on = f)$status, "valid")

  # Stages that only read the points keep the plan valid
  tri <- triangulate(filter = keep_ground())
  readonly <- reader_circles(c(273400, 273500), c(5274400, 5274500), 20) + tri + rasterize(1, tri) +
    hulls(tri) + local_maximum(3) + write_las(file.path(tempdir(), "*.las"))
  report <- pipeline_plan(readonly, on = cloud)
  expect_identical(report$status, "valid")
  expect_length(report$chunks, 2L)

  # But the queries are read from the same cloud one after the other: what a stage changed in the points
  # for a query is what the next one reads. hag() adds HAG for the first circle and cannot add it again
  # for the second. Planning does not model that, and a run changes the cloud: each run gets a new one
  p2 <- reader_circles(c(273400, 273500), c(5274400, 5274500), 20) + hag() + summarise()
  report <- pipeline_plan(p2, on = read_cloud(f, progress = FALSE))
  expect_identical(report$status, "incomplete")
  expect_null(report$valid)
  expect_length(report$chunks, 2L)
  expect_length(plan_diagnostics(report, severity = "deferred"), 1L)
  expect_length(plan_diagnostics(report, "shared_in_memory_cloud", "deferred"), 1L)
  expect_identical(validate_pipeline(p2, on = read_cloud(f, progress = FALSE), stop_on_error = TRUE)$status,
                   "incomplete")
  expect_error(exec(p2, on = read_cloud(f, progress = FALSE), ncores = sequential()), "second attribute")

  # local_maximum() only reads the points unless it flags the maxima in an attribute, and a stage placed
  # after a stop_if() still counts
  circles <- reader_circles(c(273400, 273500), c(5274400, 5274500), 20)
  for (p in list(circles + local_maximum(3, store_in_attribute = "UserData"),
                 circles + stop_if_chunk_id_below(2) + hag() + summarise()))
  {
    report <- pipeline_plan(p, on = read_cloud(f, progress = FALSE))
    expect_identical(report$status, "incomplete")
    expect_length(plan_diagnostics(report, "shared_in_memory_cloud", "deferred"), 1L)
  }

  # One query is read once: the plan is the one of a file
  p1 <- reader_circles(273400, 5274400, 20) + hag() + summarise()
  report <- pipeline_plan(p1, on = read_cloud(f, progress = FALSE))
  expect_identical(report$status, "valid")
  expect_length(report$chunks, 1L)
  expect_length(plan_diagnostics(report, "shared_in_memory_cloud"), 0L)
  expect_equal(exec(p1, on = read_cloud(f, progress = FALSE), ncores = sequential())$npoints,
               exec(p1, on = f, ncores = sequential())$npoints)

  if (requireNamespace("lidR", quietly = TRUE))
  {
    las <- eval(parse(text = "lidR::readLAS(f)")) # lidR is not a dependency
    for (input in list(las, las@data))
    {
      report <- pipeline_plan(pipeline, on = input)
      expect_identical(report$status, "invalid")
      expect_length(plan_diagnostics(report, "unsupported_chunking", "error"), 1L)
    }
  }
})

test_that("a chunk size, given to exec() or set globally, leaves the run of an in-memory input as it is",
{
  # A chunk size set for collections of files with set_exec_options() applies to every run of the
  # session: an in-memory input runs as without it, and its plan says it is ignored and is otherwise
  # the plan without it. A cloud plans valid; the schema of a data.frame is not inspected, its plan
  # is incomplete either way
  inputs <- list(data.frame = function() readRDS(plan_fixture("Example.rds")),
                 lasrcloud = function() read_cloud(plan_fixture(), progress = FALSE))
  if (requireNamespace("lidR", quietly = TRUE))
    inputs$LAS <- function() eval(parse(text = "lidR::readLAS(plan_fixture())")) # lidR is not a dependency
  pipeline <- summarise(metrics = c("count", "z_mean")) + rasterize(5, "max")
  run <- function(...)
  {
    ans <- exec(pipeline, ...)
    list(ans$summary, terra::values(ans$rasterize))
  }
  without_warning <- function(report) Filter(function(x) !identical(x$code, "chunk_ignored"), report$diagnostics)
  same_plan <- function(report, plain, kind)
  {
    expect_identical(report$status, plain$status, info = kind)
    expect_length(plan_diagnostics(report, "chunk_ignored", "warning"), 1L)
    expect_equal(without_warning(report), plain$diagnostics, info = kind)
    expect_equal(report$processing$effective, plain$processing$effective, info = kind)
    expect_equal(report$chunks, plain$chunks, info = kind)
  }
  on.exit(unset_exec_option(), add = TRUE)
  for (kind in names(inputs))
  {
    # Made before the global option is set: read_cloud() reads its file with the options of exec()
    input <- inputs[[kind]]()
    expected <- run(on = input)
    expect_equal(run(on = input, chunk = 100), expected, info = kind)
    plain <- pipeline_plan(pipeline, on = input)
    expect_identical(plain$status, if (kind == "lasrcloud") "valid" else "incomplete", info = kind)
    expect_length(plan_diagnostics(plain, "chunk_ignored"), 0L)
    same_plan(pipeline_plan(pipeline, on = input, chunk = 100), plain, kind)

    set_exec_options(chunk = 100)
    expect_equal(run(on = input), expected, info = kind)
    same_plan(pipeline_plan(pipeline, on = input), plain, kind)
    unset_exec_option()
  }
})

test_that("CRS diagnostics distinguish missing, incompatible and geographic inputs",
{
  missing <- pipeline_plan(summarise(metrics = "count"), on = plan_fixture("nocrs.las"))
  expect_gt(length(plan_diagnostics(missing, "missing_crs", "warning")), 0L)
  expect_true(missing$valid)
  # A collection in several CRS is read, each file in its own: a warning, as at execution
  inputs <- c(plan_fixture(), plan_fixture("Topography.las"))
  mixed <- pipeline_plan(summarise(), on = inputs)
  expect_identical(mixed$status, "valid")
  expect_gt(length(plan_diagnostics(mixed, "mixed_crs", "warning")), 0L)
  expect_equal(mixed$chunks[[1]]$crs$epsg, 26917)
  expect_equal(mixed$chunks[[2]]$crs$epsg, 2949)
  expect_equal(exec(summarise(), on = inputs, ncores = sequential())$npoints, 73433)

  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  geographic <- file.path(directory, "geographic.las")
  exec(set_crs(4326) + write_las(geographic), on = plan_fixture(), ncores = sequential())
  report <- pipeline_plan(rasterize(1, "max"), on = geographic)
  expect_gt(length(plan_diagnostics(report, "geographic_crs", "warning")), 0L)

  catalog <- file.path(directory, "catalog.vpc")
  missing <- pipeline_plan(write_vpc(catalog), on = plan_fixture("nocrs.las"))
  expect_identical(missing$status, "invalid")
  assigned <- pipeline_plan(set_crs(26917) + write_vpc(catalog),
                            on = plan_fixture("nocrs.las"))
  expect_true(assigned$valid)
  expect_false(file.exists(catalog))
})

test_that("each input schema is checked instead of trusting the first file",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  enriched <- file.path(directory, "enriched.las")
  exec(add_extrabytes("double", "HAG", "Height above ground") + write_las(enriched),
       on = plan_fixture(), ncores = sequential())
  for (inputs in list(c(enriched, plan_fixture()), c(plan_fixture(), enriched)))
  {
    report <- pipeline_plan(summarise(metrics = "HAG_mean"), on = inputs)
    expect_plan_error(report, "missing_attribute")
    diagnostics <- plan_diagnostics(report, "missing_attribute", "error")
    expect_true(any(vapply(diagnostics, function(x) {
      !is.null(x$input) && grepl("Example.las", x$input, fixed = TRUE)
    }, logical(1))))
    expect_true(pipeline_plan(summarise(metrics = "z_max"), on = inputs)$valid)
  }
  skipped <- pipeline_plan(summarise(metrics = "HAG_mean"),
                            on = c(enriched, plan_fixture("Topography.las")),
                            noprocess = c(FALSE, TRUE), buffer = 0)
  expect_true(skipped$valid)
  expect_true(skipped$chunks[[1]]$process)
  expect_false(skipped$chunks[[2]]$process)
  expect_false(skipped$inputs[[2]]$participates)
})

test_that("uninspected inputs and LASlib filters remain explicitly incomplete",
{
  remote <- pipeline_plan(summarise(), on = "https://example.invalid/points.copc.laz")
  expect_identical(remote$status, "incomplete")
  expect_null(remote$valid)
  expect_gt(length(plan_diagnostics(remote, severity = "deferred")), 0L)
  vpc <- pipeline_plan(summarise(metrics = "HAG_mean"), on = plan_fixture("bcts/bcts.vpc"))
  expect_identical(vpc$status, "incomplete")
  expect_null(vpc$valid)
  report <- pipeline_plan(reader(filter = "-keep_z_above 2") + summarise(),
                          on = plan_fixture())
  expect_identical(report$status, "incomplete")
  expect_null(report$valid)
})

test_that("a window passed as a function is planned like execution parses it",
{
  window <- function(z) { z * 0.1 + 2 }
  input <- plan_fixture("MixedConifer.las")
  report <- pipeline_plan(local_maximum(window), on = input)
  expect_identical(report$status, "valid")
  expect_equal(report$processing$effective$buffer, report$stages[[2]]$required_buffer)
  expect_gt(report$stages[[2]]$required_buffer, 2)

  chm <- rasterize(1, "max")
  report <- pipeline_plan(chm + local_maximum_raster(chm, window), on = input)
  expect_identical(report$status, "valid")
})

test_that("region_growing is planned on the kinds of stages execution connects",
{
  input <- plan_fixture("MixedConifer.las")
  chm <- rasterize(1, "max")
  filled <- pit_fill(chm)
  tops <- local_maximum_raster(filled, 3)
  report <- pipeline_plan(chm + filled + tops + region_growing(filled, tops), on = input)
  expect_identical(report$status, "valid")
  expect_true(report$stages[[4]]$maxima)
  expect_identical(report$stages[[3]]$output_type, "raster")

  # Two rasters are accepted by the parser and refused by the stage when it runs
  report <- pipeline_plan(chm + filled + region_growing(chm, filled), on = input)
  expect_plan_error(report, "invalid_connection")
})

test_that("the CRS of a stage is the one the engine resolved",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  input <- plan_fixture("nocrs.las")
  dtm <- file.path(directory, "dtm.tif")
  exec(set_crs(26917) + rasterize(1, "max", ofile = dtm), on = input, ncores = sequential())

  report <- pipeline_plan(set_crs(26917) + load_raster(dtm), on = input)
  expect_identical(report$status, "valid")
  expect_null(report$stages[[1]]$crs)
  expect_equal(report$stages[[2]]$crs$epsg, 26917)
  expect_equal(report$stages[[3]]$crs$epsg, 26917)

  report <- pipeline_plan(set_crs(26918) + load_raster(dtm), on = input)
  expect_plan_error(report, "raster_crs_mismatch")
})

test_that("an area of interest is planned with its chunks and accepts a chunk size",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  input <- plan_fixture("Topography.las")
  aoi <- paste0("MULTIPOLYGON(((273360 5274360, 273400 5274360, 273400 5274400, 273360 5274400, 273360 5274360)),",
                "((273600 5274600, 273640 5274600, 273640 5274640, 273600 5274640, 273600 5274600)))")
  pipeline <- reader_polygons(aoi) + write_las(file.path(directory, "*.las"))

  report <- pipeline_plan(pipeline, on = input, ncores = sequential())
  expect_identical(report$status, "valid")
  expect_length(report$chunks, 2L)
  expect_equal(unlist(report$stages[[1]]$aoi_bounds), c(273360, 5274360, 273640, 5274640))
  for (chunk in report$chunks)
  {
    expect_true(chunk$aoi)
    expect_true(chunk$query)
    expect_length(chunk$query_bounds, 4L)
    expect_equal(chunk$crs$epsg, 2949)
  }

  # With an area of interest the bounding box of each polygon is tiled on its own. Two small
  # polygons far apart must not be counted as a grid over the whole collection.
  tiled <- pipeline_plan(pipeline, on = input, chunk = 0.5, ncores = sequential())
  expect_identical(tiled$status, "valid")
  expect_length(plan_diagnostics(tiled, "plan_limit"), 0L)
  tiled <- pipeline_plan(pipeline, on = input, chunk = 20, ncores = sequential())
  expect_identical(tiled$status, "valid")
  expect_length(tiled$chunks, 8L)
  planned <- unlist(tiled$outputs[[1]]$paths)
  written <- exec(pipeline, on = input, chunk = 20, ncores = sequential())
  expect_setequal(basename(planned), basename(written))
  expect_length(list.files(directory), length(planned))

  # Without an area of interest a chunk size and queries stay incompatible, as at execution
  rectangles <- reader_rectangles(273360, 5274360, 273400, 5274400) + summarise()
  expect_identical(pipeline_plan(rectangles, on = input, chunk = 20)$status, "invalid")
  expect_error(exec(rectangles, on = input, chunk = 20), "Impossible to set chunk size with queries")
})

test_that("the chunks of a query are the chunks execution processes",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  input <- plan_fixture("Topography.las")
  pipeline <- reader_rectangles(c(273360, 273500), c(5274360, 5274500), c(273400, 273540), c(5274400, 5274540)) +
    write_las(file.path(directory, "*.las"))
  report <- pipeline_plan(pipeline, on = input, ncores = sequential())
  expect_identical(report$status, "valid")
  expect_length(report$chunks, 2L)
  expect_length(plan_diagnostics(report, "memory_sized_chunks"), 0L)
  written <- exec(pipeline, on = input, ncores = sequential())
  expect_setequal(basename(unlist(report$outputs[[1]]$paths)), basename(written))

  # A query that cannot be held in memory is split on the memory available when the pipeline
  # runs. A cloth of 1 mm over a hectare needs terabytes: the plan lists the chunks of the split
  # it would get now and does not certify them.
  heavy <- reader_rectangles(273400, 5274400, 273500, 5274500) + classify_with_csf(cloth_resolution = 0.001)
  report <- pipeline_plan(heavy, on = input, ncores = sequential())
  expect_identical(report$status, "incomplete")
  expect_gt(length(plan_diagnostics(report, "memory_sized_chunks", "deferred")), 0L)
  expect_gt(length(report$chunks), 1L)
  expect_gt(report$capabilities$memory_per_area, 1e8)
})

test_that("files the collection discards are reported instead of disappearing",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  input <- file.path(directory, "valid.las")
  expect_true(file.copy(plan_fixture(), input))
  broken <- file.path(directory, "broken.las")
  writeLines("this is not a LAS file", broken)
  contents <- list.files(directory)

  for (on in list(c(input, broken), directory))
  {
    report <- pipeline_plan(summarise(), on = on)
    expect_identical(report$status, "valid")
    expect_length(report$inputs, 1L)
    discarded <- plan_diagnostics(report, "input_discarded", "warning")
    expect_length(discarded, 1L)
    expect_identical(basename(discarded[[1]]$input), "broken.las")
    expect_equal(exec(summarise(), on = on, ncores = sequential())$npoints, 30)
  }
  expect_identical(list.files(directory), contents)
})

test_that("collections with an EPT endpoint are deferred as a whole",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  for (on in list(ept, c(plan_fixture(), ept)))
  {
    report <- pipeline_plan(summarise(), on = on)
    expect_identical(report$status, "incomplete")
    expect_null(report$chunks)
    expect_gt(length(plan_diagnostics(report, "remote_metadata", "deferred")), 0L)
    expect_length(report$inputs, length(on))
  }
})

test_that("an EPT endpoint execution may cut into cells is planned without its chunks",
{
  skip_if_not(has_omp_support())
  ept <- system.file("extdata", "ept-test-seam", "ept.json", package = "lasR")
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)

  cut <- function(pipeline, strategy = concurrent_files(2), ...)
  {
    before <- list.files(directory)
    report <- with_strategy(strategy, pipeline_plan(pipeline, on = ept, ...))
    expect_identical(list.files(directory), before)
    expect_identical(report$status, "incomplete")
    expect_null(report$chunks)
    length(plan_diagnostics(report, "ept_partitioned_chunks", "deferred")) > 0L
  }
  # What the engine execution parses says of the pipeline, which the gate of execute() asks. It
  # opens the endpoint and creates the outputs
  agnostic <- function(pipeline, ...)
  {
    json <- lasR:::.APIOPERATIONS$generate_json(pipeline, ept, lasR:::parse_options(ept, NULL, ...))
    on.exit(unlink(json))
    lasR:::.APITEST$cpp_pipeline_chunk_agnostic(json)
  }

  # The plan says execution may cut the endpoint exactly when the engine may
  pipelines <- list(summarise(), summarise(metrics = "z_max"), sort_points() + summarise(),
                    rasterize(1, "max", ofile = file.path(directory, "max.tif")),
                    write_las(file.path(directory, "*.las")), write_las(file.path(directory, "all.las")))
  for (pipeline in pipelines) expect_identical(cut(pipeline), agnostic(pipeline))
  # Given the buffer its pixels need, a streamed raster may be cut too
  raster <- rasterize(1, "max", ofile = file.path(directory, "max.tif"))
  expect_false(cut(raster))
  expect_true(cut(raster, buffer = 1))
  expect_identical(cut(raster, buffer = 1), agnostic(raster, buffer = 1))

  # Neither one chunk at a time, nor with a chunk size or independent files
  expect_true(cut(summarise()))
  expect_false(cut(summarise(), sequential()))
  expect_false(cut(summarise(), chunk = 50))
  expect_false(cut(summarise(), independent_files = TRUE))
})

test_that("every stage the engine registers is modeled by the planner or planned as unassessed",
{
  # The stages the planner has a model for. A stage registered in Engine::parse() later is not on
  # this list: its plan must name it as unassessed and cannot be valid, until a model is written
  # for it and it is added here.
  modeled <- c("add_attribute", "add_rgb", "aggregate", "build_catalog", "callback",
               "classify_with_csf", "classify_with_ipf", "classify_with_ivf", "classify_with_ptd",
               "classify_with_sor", "edit_attribute", "filter", "filter_grid", "focal", "hulls",
               "info", "keep_attributes", "keep_latest", "load_matrix", "load_raster",
               "local_maximum", "multichm", "neighborhood_metrics", "nothing", "pit_fill",
               "random_walker", "rasterize", "reader", "region_growing", "remove_attribute",
               "remove_attributes", "remove_rgb", "sampling_pixel", "sampling_poisson",
               "sampling_voxel", "set_crs", "sort", "spikefree", "stop_if", "summarise", "svd",
               "transform_crs", "transform_with", "triangulate", "write_las", "write_lax",
               "write_pcd", "write_vpc", "xptr")
  registered <- lasR:::.APITEST$registered_stages()
  expect_gt(length(registered), 40L)
  expect_length(setdiff(modeled, registered), 0L)

  for (name in registered)
  {
    # A bare stage is enough: whether the planner knows a stage does not depend on its options
    stage <- lasR:::.APIOPERATIONS$make_stage(name, stats::setNames(list(), character()))
    report <- pipeline_plan(stage, on = plan_fixture())
    unassessed <- Filter(function(x) identical(x$stage, name),
                         plan_diagnostics(report, "unmodeled_stage", "deferred"))
    expect_identical(length(unassessed) > 0L, !(name %in% modeled), info = name)
    if (!(name %in% modeled)) expect_false(identical(report$status, "valid"), info = name)
  }
})

test_that("stages and options the planner does not know keep a plan from being valid",
{
  make <- lasR:::.APIOPERATIONS$make_stage
  known <- make("summarise", list(zwbin = 2, iwbin = 50))
  report <- pipeline_plan(known, on = plan_fixture())
  expect_identical(report$status, "valid")
  expect_true(report$stages[[2]]$modeled)
  expect_length(report$stages[[2]]$unmodeled_options, 0L)

  # An option added to a stage after the planner was written
  unknown <- make("summarise", list(zwbin = 2, iwbin = 50, later_option = TRUE))
  for (report in list(pipeline_plan(unknown, on = plan_fixture()), pipeline_plan(unknown)))
  {
    expect_identical(report$status, "incomplete")
    expect_null(report$valid)
    diagnostics <- plan_diagnostics(report, "unmodeled_option", "deferred")
    expect_length(diagnostics, 1L)
    expect_identical(diagnostics[[1]]$stage, "summarise")
    expect_identical(diagnostics[[1]]$option, "later_option")
  }
  report <- pipeline_plan(unknown, on = plan_fixture())
  expect_true(report$stages[[2]]$modeled)
  expect_identical(unlist(report$stages[[2]]$unmodeled_options), "later_option")
  expect_identical(validate_pipeline(unknown, on = plan_fixture(), stop_on_error = TRUE)$status,
                   "incomplete")

  # A stage without an option its parser needs is refused, where it used to be read without it
  incomplete <- list(matrix = make("load_matrix", stats::setNames(list(), character())),
                     method = make("rasterize", list(res = 1)))
  for (option in names(incomplete))
  {
    missing <- paste0("key '", option, "' not found")
    report <- pipeline_plan(incomplete[[option]], on = plan_fixture())
    expect_plan_error(report, "invalid_configuration")
    expect_match(plan_diagnostics(report, "invalid_configuration")[[1]]$message, missing, fixed = TRUE)
    expect_error(exec(incomplete[[option]], on = plan_fixture()), missing, fixed = TRUE)
  }

  # A stage the planner does not know is named even when the engine refuses it too
  report <- pipeline_plan(make("later_stage", list(a = 1)), on = plan_fixture())
  expect_identical(report$status, "invalid")
  diagnostics <- plan_diagnostics(report, "unmodeled_stage", "deferred")
  expect_length(diagnostics, 1L)
  expect_identical(diagnostics[[1]]$stage, "later_stage")
})

test_that("a configuration without a catalog is run with a fractional buffer",
{
  # A hand-written configuration (lasRui) gives its files and its buffer to the run. The buffer is a
  # number, as on a catalog, where it used to be truncated to an integer
  config <- sprintf('{"processing": {"files": ["%s"], "buffer": 10.5, "verbose": true, "progress": false,
    "ncores": [1], "strategy": "sequential"}, "pipeline": [{"algoname": "reader", "uid": "r", "filter": ""},
    {"algoname": "summarise", "uid": "s", "zwbin": 2, "iwbin": 50, "filter": ""}]}', plan_fixture("Topography.las"))
  path <- tempfile(fileext = ".json")
  on.exit(unlink(path), add = TRUE)
  writeLines(config, path)
  printed <- capture.output(lasR:::.APIOPERATIONS$excecute_pipeline(path))
  expect_true(any(grepl("Buffer: 10.5", printed, fixed = TRUE)))
  expect_equal(lasR:::.APITEST$plan_json(config)$processing$effective$buffer, 10.5)
})

test_that("processing and catalog options of a later version are planned as unassessed",
{
  plan <- function(...) plan_configuration(summarise(), plan_fixture(), ...)
  codes <- function(report, severity) vapply(plan_diagnostics(report, severity = severity),
                                             function(x) x$code, character(1))

  expect_identical(plan()$status, "valid")

  # An option execution does not know is unassessed whatever it is set to
  for (report in list(plan(processing = '"later_option": false,'), plan(catalog = '"later_option": false,')))
  {
    expect_identical(report$status, "incomplete")
    options <- plan_diagnostics(report, "unmodeled_option", "deferred")
    expect_length(options, 1L)
    expect_identical(options[[1]]$option, "later_option")
  }

  # An option execution knows and the planner has no model for is unassessed when it is used, not
  # when it is written: the R and Python API write every option of a run in every configuration.
  # At the value execution takes when the option is absent it changes nothing. 'files' is one:
  # execution reads it for a configuration without catalog, and takes none when it is absent
  report <- plan(processing = '"files": null,')
  expect_identical(report$status, "valid")
  expect_length(plan_diagnostics(report, "unmodeled_option"), 0L)
  report <- plan(processing = '"files": ["tile.las"],')
  expect_identical(report$status, "incomplete")
  options <- plan_diagnostics(report, "unmodeled_option", "deferred")
  expect_length(options, 1L)
  expect_identical(options[[1]]$option, "files")

  # The independent files mode, mirrored on the catalog, has a model: see the test of the mode
  for (value in c("false", "true"))
  {
    member <- sprintf('"independent_files": %s,', value)
    report <- plan(processing = member, catalog = member)
    expect_identical(report$status, "valid")
    expect_length(plan_diagnostics(report, "unmodeled_option"), 0L)
  }

  # What checkpoint and resume add. Unset, they change nothing; set, the plan defers to execution
  expect_identical(plan(processing = '"checkpoint": "", "resume": false,')$status, "valid")
  for (resume in c("false", "true"))
  {
    report <- plan(processing = sprintf('"checkpoint": "/data/job", "resume": %s,', resume))
    expect_identical(report$status, "incomplete")
    expect_identical(codes(report, "deferred"), "checkpoint_validation_deferred")
    expect_length(plan_diagnostics(report, "unmodeled_option"), 0L)
  }
  # 'resume' without a checkpoint is refused by execution itself
  report <- plan(processing = '"checkpoint": "", "resume": true,')
  expect_plan_error(report, "invalid_configuration")
  expect_match(plan_diagnostics(report, "invalid_configuration")[[1]]$message,
               "'resume' requires a checkpoint directory", fixed = TRUE)

  # The same through the R interface: a plan never creates the checkpoint directory
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  job <- file.path(directory, "job")
  writer <- write_las(file.path(directory, "*.las"))
  expect_identical(pipeline_plan(writer, on = plan_fixture())$status, "valid")
  for (resume in c(FALSE, TRUE))
  {
    report <- pipeline_plan(writer, on = plan_fixture(), checkpoint = job, resume = resume)
    expect_identical(report$status, "incomplete")
    expect_identical(codes(report, "deferred"), "checkpoint_validation_deferred")
  }
  expect_plan_error(pipeline_plan(writer, on = plan_fixture(), resume = TRUE), "invalid_configuration")
  expect_length(list.files(directory), 0L)
})

test_that("independent files are planned as the jobs execution runs",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)

  # Two acquisitions of the same area, and the same two under one name in two folders
  points <- expand.grid(X = c(0, 1, 2), Y = c(0, 1, 2))
  points$Z <- 3
  files <- file.path(directory, c("survey_2023.las", "survey_2024.las"))
  for (file in files) exec(set_crs(32617) + write_las(file), points, ncores = sequential())
  same <- file.path(directory, c("2023", "2024"), "tile.las")
  for (i in seq_along(same))
  {
    dir.create(dirname(same[i]))
    file.copy(files[i], same[i])
  }
  dir.create(file.path(directory, "out"))
  output <- file.path(directory, "out", "*.las")
  stages <- function(report) vapply(report$outputs, function(x) x$stage, character(1))
  written <- function(report) basename(unlist(report$outputs[[match("write_las", stages(report))]]$paths))
  refusals <- function(report) vapply(plan_diagnostics(report, "invalid_configuration", "error"),
                                      function(x) x$message, character(1))

  # Unused, the mode changes nothing. R and Python write it in every configuration
  pipeline <- triangulate() + write_las(output)
  default <- pipeline_plan(pipeline, on = files)
  expect_identical(default$status, "valid")
  expect_false(default$processing$effective$independent_files)
  expect_gt(default$processing$effective$buffer, 0)
  expect_length(default$chunks[[1]]$neighbor_files, 1L)
  expect_true("automatic_spatial_index" %in% stages(default))
  expect_equal(pipeline_plan(pipeline, on = files, independent_files = FALSE), default)

  # Used, each file is a job read alone: no neighbour, no buffer whatever the stages ask for,
  # and no spatial index to find neighbours with
  report <- pipeline_plan(pipeline, on = files, independent_files = TRUE)
  expect_identical(report$status, "valid")
  expect_true(report$processing$requested$independent_files)
  expect_true(report$processing$effective$independent_files)
  expect_equal(report$processing$effective$buffer, 0)
  expect_equal(report$capabilities$required_buffer, 0)
  expect_length(report$chunks, 2L)
  for (chunk in report$chunks)
  {
    expect_length(chunk$neighbor_files, 0L)
    expect_length(chunk$main_files, 1L)
    expect_equal(chunk$buffer, 0)
    expect_false(chunk$query)
  }
  expect_length(plan_diagnostics(report, "buffer_adjusted"), 0L)
  expect_length(plan_diagnostics(report, "buffer_disabled", "warning"), 1L)
  expect_length(plan_diagnostics(report, "unmodeled_option"), 0L)
  expect_false("automatic_spatial_index" %in% stages(report))
  expect_setequal(written(report), basename(files))
  expect_length(plan_diagnostics(pipeline_plan(summarise(), on = files, independent_files = TRUE),
                                 "buffer_disabled"), 0L)
  expect_output(print(report), "Independent files")

  # The run agrees: two jobs, each with the points of its file
  expect_equal(exec(summarise(), on = files, independent_files = TRUE, ncores = sequential())$npoints, 18)
  expect_equal(exec(summarise(), on = files, ncores = sequential())$npoints, 36)

  # The processing option wins over the one the catalog carries, as execution resolves the two
  catalog_only <- plan_configuration(summarise(), files, catalog = '"independent_files": true,')
  expect_true(catalog_only$processing$effective$independent_files)
  expect_length(catalog_only$chunks[[1]]$neighbor_files, 0L)
  overridden <- plan_configuration(summarise(), files, processing = '"independent_files": false,',
                                   catalog = '"independent_files": true,')
  expect_false(overridden$processing$effective$independent_files)
  expect_length(overridden$chunks[[1]]$neighbor_files, 1L)

  # A raster that is not written per file receives every job: where files overlap the last one wins
  chm <- file.path(directory, "out", "chm.tif")
  report <- pipeline_plan(rasterize(1, "max", ofile = chm), on = files, independent_files = TRUE)
  expect_identical(report$status, "valid")
  overlap <- plan_diagnostics(report, "independent_overlap", "warning")
  expect_length(overlap, 1L)
  expect_identical(overlap[[1]]$stage, "rasterize")
  per_file <- rasterize(1, "max", ofile = file.path(directory, "out", "*.tif"))
  expect_length(plan_diagnostics(pipeline_plan(per_file, on = files, independent_files = TRUE),
                                 "independent_overlap"), 0L)
  expect_length(plan_diagnostics(pipeline_plan(rasterize(1, "max", ofile = chm), on = files),
                                 "independent_overlap"), 0L)

  # What execution refuses of the mode is an error of the plan, in the words of execution
  refused <- function(pipeline, on, pattern, ...)
  {
    report <- pipeline_plan(pipeline, on = on, independent_files = TRUE, ...)
    expect_plan_error(report, "invalid_configuration")
    expect_match(refusals(report), pattern, fixed = TRUE)
    expect_error(exec(pipeline, on = on, independent_files = TRUE, ...), pattern, fixed = TRUE)
  }
  refused(keep_latest(res = 1) + write_las(output), files, "keep_latest compares the acquisitions that share a chunk")
  aoi <- "POLYGON((-1 -1, 3 -1, 3 3, -1 3, -1 -1))"
  for (query in list(reader_polygons(aoi), reader(aoi = aoi), reader_circles(1, 1, 1), reader_rectangles(0, 0, 2, 2)))
    refused(query + write_las(output), files, "independent_files cannot be combined with spatial-query readers")
  refused(summarise(), files, "independent_files requires buffer = 0 and chunk = 0", buffer = 10)
  refused(summarise(), files, "independent_files requires buffer = 0 and chunk = 0", chunk = 10)
  refused(summarise(), points, "independent_files requires file input")
  refused(write_las(output), same, "would both write")
  refused(rasterize(1, "max", ofile = chm) + write_pcd(file.path(directory, "out", "*.pcd")), same, "would both write")

  # A buffer or a chunk size given in the configuration, to the run or on the catalog
  for (member in c('"buffer": 5,', '"chunk": 5,'))
  {
    for (report in list(plan_configuration(summarise(), files, processing = paste('"independent_files": true,', member)),
                        plan_configuration(summarise(), files, processing = '"independent_files": true,', catalog = member)))
    {
      expect_plan_error(report, "invalid_configuration")
      expect_match(refusals(report), "independent_files requires buffer = 0 and chunk = 0", fixed = TRUE)
    }
  }

  # Without a wildcard, or with one of the two files left out, the jobs do not compete for a name
  expect_identical(pipeline_plan(write_las(file.path(directory, "out", "merged.las")), on = same,
                                 independent_files = TRUE)$status, "valid")
  report <- pipeline_plan(write_las(output), on = same, independent_files = TRUE, noprocess = c(FALSE, TRUE))
  expect_identical(report$status, "valid")
  expect_identical(written(report), "tile.las")

  # Inputs the plan does not open are refused what the mode refuses whatever they hold. Two EPT
  # endpoints are both named 'ept', and remote files are named after their URL
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  other <- file.path(directory, "other", "ept.json")
  dir.create(dirname(other))
  file.copy(list.files(dirname(ept), full.names = TRUE), dirname(other), recursive = TRUE)
  refused(write_las(output), c(ept, other), "Every EPT endpoint is named 'ept'")
  refused(keep_latest(res = 1) + write_las(output), ept, "keep_latest compares the acquisitions that share a chunk")
  remote <- c("https://example.invalid/2023/tile.copc.laz", "https://example.invalid/2024/tile.copc.laz")
  report <- pipeline_plan(write_las(output), on = remote, independent_files = TRUE)
  expect_plan_error(report, "invalid_configuration")
  expect_match(refusals(report), "2024/tile.copc.laz' would both write", fixed = TRUE)
  report <- pipeline_plan(write_las(output), on = remote, independent_files = TRUE, noprocess = c(FALSE, TRUE))
  expect_identical(report$status, "incomplete")
  expect_identical(pipeline_plan(write_las(output), on = remote)$status, "incomplete")

  # A local file given with them is not opened either, and execution leaves it out when it cannot
  # read it: a name it shares with another input is a refusal the plan names but cannot vouch for
  for (on in list(c(same[1], "https://example.invalid/2024/tile.laz"), c(same, remote[1])))
  {
    report <- pipeline_plan(write_las(output), on = on, independent_files = TRUE)
    expect_identical(report$status, "incomplete")
    names <- plan_diagnostics(report, "independent_output_names", "deferred")
    expect_length(names, 1L)
    expect_match(names[[1]]$message, "would both write", fixed = TRUE)
  }
  report <- pipeline_plan(write_las(output), on = c(files, remote[1]), independent_files = TRUE)
  expect_identical(report$status, "incomplete")
  expect_length(plan_diagnostics(report, "independent_output_names"), 0L)

  # What is left is deferred as for any input that is not opened, without the buffer of the stages
  for (on in list(ept, c(ept, other), remote[1]))
  {
    report <- pipeline_plan(triangulate() + write_las(file.path(directory, "out", "merged.las")), on = on,
                            independent_files = TRUE)
    expect_identical(report$status, "incomplete")
    expect_gt(length(plan_diagnostics(report, "remote_metadata", "deferred")), 0L)
    expect_equal(report$processing$effective$buffer, 0)
    expect_length(plan_diagnostics(report, "buffer_disabled", "warning"), 1L)
  }

  # The same holds for a pipeline planned without inputs
  report <- pipeline_plan(triangulate() + write_pcd(file.path(directory, "out", "*.pcd")), independent_files = TRUE)
  expect_identical(report$status, "incomplete")
  expect_true(report$processing$effective$independent_files)
  expect_equal(report$processing$effective$buffer, 0)
  expect_length(plan_diagnostics(report, "pcd_buffer"), 0L)
  expect_plan_error(pipeline_plan(triangulate() + write_pcd(file.path(directory, "out", "*.pcd"))), "pcd_buffer")
  report <- pipeline_plan(keep_latest(), independent_files = TRUE)
  expect_plan_error(report, "invalid_configuration")
  expect_match(refusals(report), "keep_latest compares the acquisitions that share a chunk", fixed = TRUE)
  expect_identical(pipeline_plan(keep_latest())$status, "incomplete")

  # No plan wrote anything, and no refused run did
  expect_length(list.files(file.path(directory, "out")), 0L)
  expect_setequal(list.files(directory), c("2023", "2024", "other", "out", basename(files)))
})

test_that("keep_latest, multichm and random_walker are planned from the rules of their stages",
{
  # keep_latest cannot run without the attribute it orders the acquisitions by
  report <- pipeline_plan(keep_latest(), on = plan_fixture())
  expect_identical(report$status, "valid")
  expect_identical(unlist(report$stages[[2]]$required_attributes), "gpstime")
  absent <- keep_latest(use_attribute = "Amplitude")
  report <- pipeline_plan(absent, on = plan_fixture())
  expect_plan_error(report, "missing_attribute")
  expect_identical(plan_diagnostics(report, "missing_attribute")[[1]]$attribute, "Amplitude")
  expect_error(exec(absent, on = plan_fixture()), "No attribute 'Amplitude' found")
  expect_identical(pipeline_plan(absent, on = plan_fixture("extra_byte.las"))$status, "valid")

  # multichm validates its own parameters and runs on any cloud: without first returns its
  # closed-stand gate stays open
  input <- plan_fixture("MixedConifer.las")
  expect_identical(pipeline_plan(multichm(), on = input)$status, "valid")
  expect_identical(pipeline_plan(multichm(ws = function(z) { z * 0.1 + 2 }), on = input)$status, "valid")
  expect_identical(pipeline_plan(multichm(report = "depth"), on = input)$status, "invalid")
  gate <- multichm(cover_min = 0.6, depth_max = 4)
  expect_identical(pipeline_plan(gate, on = input)$status, "valid")
  expect_identical(pipeline_plan(gate, on = plan_fixture("pcd_binary.pcd"))$status, "valid")
  expect_error(exec(gate, on = plan_fixture("pcd_binary.pcd"), ncores = sequential()), NA)

  # Any tree top stage seeds the segmentations, on any raster
  chm <- rasterize(1, "max")
  tops <- multichm()
  expect_identical(pipeline_plan(chm + tops + region_growing(chm, tops), on = input)$status, "valid")
  report <- pipeline_plan(chm + tops + random_walker(chm, tops, max_cr = 12), on = input)
  expect_identical(report$status, "valid")
  expect_equal(report$stages[[4]]$required_buffer, 12)
  expect_identical(report$stages[[4]]$output_type, "raster")
  filled <- pit_fill(chm)
  expect_plan_error(pipeline_plan(chm + filled + random_walker(chm, filled), on = input),
                    "invalid_connection")
})

test_that("transform_crs is planned with the refusals of its stage",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  input <- plan_fixture()
  dir.create(file.path(directory, "written"))
  output <- file.path(directory, "written", "*.las")

  # The stages after it work in the target CRS
  dtm <- file.path(directory, "dtm.tif")
  exec(transform_crs(32617) + rasterize(1, "max", ofile = dtm), on = input, ncores = sequential())
  pipeline <- transform_crs(32617) + load_raster(dtm) + write_vpc(file.path(directory, "catalog.vpc"))
  report <- pipeline_plan(pipeline, on = input)
  expect_identical(report$status, "valid")
  expect_equal(report$stages[[1]]$crs$epsg, 26917)
  expect_equal(report$stages[[2]]$crs$epsg, 32617)
  expect_equal(report$stages[[4]]$crs$epsg, 32617)
  expect_plan_error(pipeline_plan(load_raster(dtm), on = input), "raster_crs_mismatch")
  report <- pipeline_plan(transform_crs(4326) + rasterize(0.0001, "max"), on = input)
  expect_identical(report$status, "valid")
  expect_identical(plan_diagnostics(report, "geographic_crs", "warning")[[1]]$stage, "rasterize")

  # Without a source CRS there is nothing to reproject from
  nocrs <- plan_fixture("nocrs.las")
  expect_plan_error(pipeline_plan(transform_crs(32617) + write_las(output), on = nocrs), "unknown_source_crs")
  expect_error(exec(transform_crs(32617) + write_las(output), on = nocrs), "the source CRS is unknown")
  expect_identical(pipeline_plan(set_crs(26917) + transform_crs(32617) + write_las(output), on = nocrs)$status,
                   "valid")
  expect_identical(pipeline_plan(transform_crs(32617))$status, "incomplete")
  expect_length(plan_diagnostics(pipeline_plan(transform_crs(32617)), "unknown_source_crs"), 0L)

  # A target that describes the heights needs a source that describes them too
  heights <- transform_crs("EPSG:32617+5703") + write_las(output)
  expect_plan_error(pipeline_plan(heights, on = input), "vertical_crs_missing")
  expect_error(exec(heights, on = input), "the target describes the heights but the source does not")

  # and a transformation between the two: the plan asks PROJ for it like execution does
  described <- file.path(directory, "described.las")
  exec(set_crs("EPSG:26917+5703") + write_las(described), on = input, ncores = sequential())
  vertical <- transform_crs("EPSG:32617+5773") + write_las(output)
  executed <- try(exec(vertical, on = described, ncores = sequential()), silent = TRUE)
  report <- pipeline_plan(vertical, on = described)
  if (inherits(executed, "try-error"))
  {
    expect_match(conditionMessage(attr(executed, "condition")), "no vertical transformation")
    expect_plan_error(report, "transformation_unavailable")
  }
  else
    expect_identical(report$status, "valid")

  # A mesh built before the reprojection cannot be used after it: the stages refuse the connection
  mesh <- triangulate()
  stale <- mesh + transform_crs(32617) + rasterize(1, mesh)
  report <- pipeline_plan(stale, on = input)
  expect_plan_error(report, "invalid_configuration")
  expect_match(plan_diagnostics(report, "invalid_configuration")[[1]]$message, "cannot use a triangulation built before transform_crs")
  expect_error(exec(stale, on = input), "cannot use a triangulation built before transform_crs")

  # Files in several CRS are each reprojected from their own
  report <- pipeline_plan(transform_crs(4326) + summarise(), on = c(input, plan_fixture("Topography.las")))
  expect_identical(report$status, "valid")
  expect_setequal(list.files(directory), c("described.las", "dtm.tif", "written"))
})

test_that("transform_crs on an in-memory point cloud is planned from the CRS of the cloud, as it runs",
{
  # read_cloud() keeps the CRS of its file in the header of the cloud, and execution reprojects from it.
  # The plan sees it too: the cloud plans as its file does, and the run gives the points of the file's
  # run. transform_crs() moves the points of the cloud it runs on: each run gets a new one
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  f <- plan_fixture("Topography.las")
  pipeline <- function(name) reader() + transform_crs(32617) + write_las(file.path(directory, name)) + summarise()

  cloud <- read_cloud(f, progress = FALSE)
  report <- pipeline_plan(pipeline("cloud.las"), on = cloud)
  expect_identical(report$status, "valid")
  expect_length(plan_diagnostics(report, "unknown_source_crs"), 0L)
  expect_equal(report$inputs[[1]]$crs$epsg, 2949)
  expect_equal(report$stages[[1]]$crs$epsg, 2949)
  expect_equal(report$stages[[2]]$crs$epsg, 32617)
  expect_identical(validate_pipeline(pipeline("cloud.las"), on = cloud, stop_on_error = TRUE)$status, "valid")
  expect_identical(pipeline_plan(pipeline("file.las"), on = f)$status, "valid")
  expect_length(list.files(directory), 0L)

  on_cloud <- exec(pipeline("cloud.las"), on = cloud, ncores = sequential())
  on_file <- exec(pipeline("file.las"), on = f, ncores = sequential())
  expect_equal(on_cloud$summary$npoints, 73403)
  expect_equal(on_cloud$summary$npoints, on_file$summary$npoints)
  sorted <- function(name)
  {
    d <- read_las(file.path(directory, name), "xyz")[, c("X", "Y", "Z")]
    d <- d[order(d$X, d$Y, d$Z), ]
    rownames(d) <- NULL
    d
  }
  expect_equal(sorted("cloud.las"), sorted("file.las"))

  # A cloud without a CRS has nothing to reproject from, in memory as on its file
  nocrs <- read_cloud(plan_fixture("nocrs.las"), progress = FALSE)
  expect_plan_error(pipeline_plan(pipeline("nocrs.las"), on = nocrs), "unknown_source_crs")
  expect_error(validate_pipeline(pipeline("nocrs.las"), on = nocrs, stop_on_error = TRUE), "the source CRS is unknown")
  expect_error(exec(pipeline("nocrs.las"), on = nocrs, ncores = sequential()), "the source CRS is unknown")

  # A VPC lists files, which a cloud has not: the plan refuses it with the run, whatever the CRS
  for (input in list(read_cloud(f, progress = FALSE), nocrs))
  {
    vpc <- file.path(directory, "cloud.vpc")
    expect_plan_error(pipeline_plan(write_vpc(vpc), on = input), "unsupported_input")
    expect_error(exec(write_vpc(vpc), on = input), "with an in-memory point cloud")

    # With a CRS given upstream it used to run, and wrote a VPC listing a file named "xptr"
    expect_plan_error(pipeline_plan(set_crs(2949) + write_vpc(vpc), on = input), "unsupported_input")
    expect_error(exec(set_crs(2949) + write_vpc(vpc), on = input), "with an in-memory point cloud")
    expect_false(file.exists(vpc))
  }
})

test_that("planning builds no coordinate transformation that could download grids",
{
  skip_on_cran()
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)

  # Two files in datums that PROJ relates with grids it does not ship (NAD27 and NAD83): told to
  # use the network, it fetches them to express the extent of one file in the CRS of the other
  nad27 <- file.path(directory, "nad27.las")
  exec(set_crs(26717) + write_las(nad27), on = plan_fixture(), ncores = sequential())

  # PROJ reads PROJ_NETWORK when it starts, so the plans are made by another R process. Its
  # network endpoint is a port of this machine nothing listens on, and its cache an empty
  # directory: a plan that asked for a grid would create the cache there
  cache <- file.path(directory, "proj")
  dir.create(cache)
  script <- file.path(directory, "plans.R")
  writeLines(c(
    'library(lasR)',
    'inputs <- commandArgs(TRUE)',
    'plans <- list(',
    '  mixed = pipeline_plan(summarise(), on = inputs),',
    '  raster = pipeline_plan(rasterize(5, "max"), on = inputs),',
    '  reprojected = pipeline_plan(transform_crs(4326) + summarise(), on = inputs[1]),',
    '  without_inputs = pipeline_plan(transform_crs(4326)),',
    '  one_crs = pipeline_plan(summarise(), on = inputs[1]))',
    'for (name in names(plans))',
    '  cat("PLAN", name, plans[[name]]$status,',
    '      vapply(plans[[name]]$diagnostics, function(x) x$code, character(1)), "\n")'), script)
  variables <- c(PROJ_NETWORK = "ON", PROJ_NETWORK_ENDPOINT = "http://127.0.0.1:1",
                 PROJ_USER_WRITABLE_DIRECTORY = cache,
                 R_LIBS = paste(.libPaths(), collapse = .Platform$path.sep))
  previous <- Sys.getenv(names(variables), unset = NA)
  restore <- function()
  {
    set <- !is.na(previous)
    if (any(set)) do.call(Sys.setenv, as.list(previous[set]))
    Sys.unsetenv(names(previous)[!set])
  }
  on.exit(restore(), add = TRUE)
  do.call(Sys.setenv, as.list(variables))
  output <- suppressWarnings(system2(file.path(R.home("bin"), "Rscript"),
                                     c("--vanilla", shQuote(script), shQuote(plan_fixture()), shQuote(nad27)),
                                     stdout = TRUE, stderr = TRUE))
  restore()

  # Every plan that needs a transformation is deferred, and PROJ was never asked for a grid
  plans <- trimws(sub("^PLAN ", "", grep("^PLAN ", output, value = TRUE)))
  expect_setequal(plans, c("mixed incomplete proj_network", "raster incomplete proj_network",
                           "reprojected incomplete proj_network",
                           "without_inputs incomplete missing_inputs proj_network", "one_crs valid"))
  expect_length(list.files(cache, all.files = TRUE, no.. = TRUE), 0L)
})

test_that("add_rgb on an input that already has colours is planned as the no-op it is",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  coloured <- file.path(directory, "coloured.las")
  exec(add_rgb() + write_las(coloured), on = plan_fixture(), ncores = sequential())

  # Execution keeps the colours of the file and succeeds
  again <- file.path(directory, "again.las")
  exec(add_rgb() + write_las(again), on = coloured, ncores = sequential())
  expect_true(all(c("R", "G", "B") %in% names(read_las(again))))

  pipeline <- add_rgb() + summarise(metrics = "R_mean")
  report <- pipeline_plan(pipeline, on = coloured)
  expect_identical(report$status, "valid")
  expect_length(plan_diagnostics(report, "attribute_collision"), 0L)
  existing <- plan_diagnostics(report, "attribute_exists", "warning")
  expect_length(existing, 1L)
  expect_identical(existing[[1]]$stage, "add_rgb")
  expect_identical(validate_pipeline(pipeline, on = coloured, stop_on_error = TRUE)$status,
                   "valid")

  # Without colours in the input the stage still adds them
  report <- pipeline_plan(pipeline, on = plan_fixture())
  expect_identical(report$status, "valid")
  expect_length(plan_diagnostics(report, "attribute_exists"), 0L)
})

test_that("write_las is planned with the version and point format its writer accepts",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  output <- file.path(directory, "*.las")
  example <- plan_fixture()
  las14 <- plan_fixture("las14_pdrf6.laz")

  # The writer derives the point format from the attributes that reach it and refuses a version
  # that cannot hold it. The plan asks the writer's own rule and reports its message
  refused <- function(pipeline, on, pattern)
  {
    report <- pipeline_plan(pipeline, on = on)
    expect_plan_error(report, "invalid_las_format")
    diagnostic <- plan_diagnostics(report, "invalid_las_format", "error")[[1]]
    expect_match(diagnostic$message, pattern, fixed = TRUE)
    expect_identical(diagnostic$stage, "write_las")
    expect_error(exec(pipeline, on = on, ncores = sequential()), pattern, fixed = TRUE)
  }
  refused(write_las(output, version = 2), las14, "pdrf > 5 is not compatible with version < 4")
  refused(add_rgb() + write_las(output, version = 1), example, "pdrf > 1 is not compatible with version < 2")
  # Formats 4 and 5 need LAS 1.3, which the writer does not choose by itself
  refused(write_las(output, pdrf = 4), example, "pdrf > 3 is not compatible with version < 3")

  # What the writer accepts is valid, and runs. The attributes that count are the ones that reach
  # the stage: colours added and removed again leave the format of the file
  accepted <- list(write_las(output), write_las(output, version = 1), write_las(output, pdrf = 0),
                   write_las(output, version = 4), write_las(output, pdrf = 6),
                   write_las(output, version = 4, pdrf = 6),
                   add_rgb() + remove_attribute("R") + remove_attribute("G") + remove_attribute("B") +
                     write_las(output, version = 1),
                   add_rgb() + write_las(output, version = 2))
  for (pipeline in accepted)
  {
    expect_identical(pipeline_plan(pipeline, on = example)$status, "valid")
    expect_error(exec(pipeline, on = example, ncores = sequential()), NA)
    unlink(list.files(directory, full.names = TRUE))
  }
  for (pipeline in list(write_las(output, pdrf = 1), write_las(output, version = 4), write_las(output)))
  {
    report <- pipeline_plan(pipeline, on = las14)
    expect_length(plan_diagnostics(report, "invalid_las_format"), 0L)
    expect_identical(report$status, "valid")
    expect_error(exec(pipeline, on = las14, ncores = sequential()), NA)
    unlink(list.files(directory, full.names = TRUE))
  }

  # Without inputs the attributes are unknown and nothing is reported about the format
  report <- pipeline_plan(add_rgb() + write_las(output, version = 1))
  expect_identical(report$status, "incomplete")
  expect_length(plan_diagnostics(report, "invalid_las_format"), 0L)

  # Two files whose attributes need different formats. One output per file: each file is written
  # with its own header, and the one with colours is refused
  inputs <- file.path(directory, "inputs")
  dir.create(inputs)
  plain <- file.path(inputs, "plain.las")
  coloured <- file.path(inputs, "coloured.las")
  file.copy(example, plain)
  exec(add_rgb() + write_las(coloured), on = example, ncores = sequential())
  report <- pipeline_plan(write_las(output, version = 1), on = c(plain, coloured))
  expect_plan_error(report, "invalid_las_format")
  diagnostics <- plan_diagnostics(report, "invalid_las_format", "error")
  expect_length(diagnostics, 1L)
  expect_identical(basename(diagnostics[[1]]$input), "coloured.las")
  expect_error(exec(write_las(output, version = 1), on = c(plain, coloured), ncores = sequential()),
               "pdrf > 1 is not compatible with version < 2", fixed = TRUE)
  unlink(list.files(directory, pattern = "[.]las$", full.names = TRUE))

  # One merged output is written with the format of the chunk that reaches the writer first. The
  # plan cannot tell which one it is when only some are refused: it defers
  merged <- file.path(directory, "merged.las")
  for (on in list(c(plain, coloured), c(coloured, plain)))
  {
    report <- pipeline_plan(write_las(merged, version = 1), on = on)
    expect_identical(report$status, "incomplete")
    expect_length(plan_diagnostics(report, "las_format_order", "deferred"), 1L)
    expect_length(plan_diagnostics(report, "invalid_las_format"), 0L)
  }
  expect_error(exec(write_las(merged, version = 1), on = c(plain, coloured), ncores = sequential()), NA)
  unlink(merged)
  expect_error(exec(write_las(merged, version = 1), on = c(coloured, plain), ncores = sequential()),
               "pdrf > 1 is not compatible with version < 2", fixed = TRUE)
  # and it is an error when every chunk is refused
  expect_plan_error(pipeline_plan(add_rgb() + write_las(merged, version = 1), on = c(plain, coloured)),
                    "invalid_las_format")
})

test_that("the restrictions of the PCD reader are planned as the errors execution raises",
{
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  tiles <- file.path(directory, c("a.pcd", "b.pcd"))
  for (tile in tiles)
  {
    expect_true(file.copy(plan_fixture("pcd_binary.pcd"), tile))
    expect_true(file.copy(plan_fixture("pcd_binary.bbox"), sub("pcd$", "bbox", tile)))
  }
  contents <- list.files(directory)
  cases <- list(
    list(code = "pcd_reader_filter", on = tiles[1], with = list(),
         pipeline = reader(filter = "Z > 5") + summarise(),
         message = "Filters are not enabled for PCD files yet"),
    list(code = "pcd_reader_buffer", on = tiles, with = list(buffer = 5),
         pipeline = summarise(),
         message = "PCD file reader cannot read buffered PCD files yet"),
    list(code = "pcd_reader_multiple_files", on = tiles, with = list(),
         pipeline = reader_rectangles(-120, -24, -118, -22) + summarise(),
         message = "PCD file reader cannot read multiple PCD files yet")
  )
  for (case in cases)
  {
    options <- c(case$with, list(ncores = sequential()))
    expect_error(exec(case$pipeline, on = case$on, with = options), case$message, fixed = TRUE)
    report <- pipeline_plan(case$pipeline, on = case$on, with = options)
    expect_plan_error(report, case$code)
    diagnostic <- plan_diagnostics(report, case$code, "error")[[1]]
    expect_true(grepl(case$message, diagnostic$message, fixed = TRUE))
  }
  # One tile, no filter and no buffer is what the reader supports
  expect_identical(pipeline_plan(summarise(), on = tiles[1], ncores = sequential())$status, "valid")
  expect_identical(list.files(directory), contents)
})

test_that("outputs are matched with inputs and with each other under any of their names",
{
  skip_on_os("windows")
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  input <- file.path(directory, "input.las")
  expect_true(file.copy(plan_fixture(), input))
  hard <- file.path(directory, "hard.las")
  soft <- file.path(directory, "soft.las")
  expect_true(file.link(input, hard))
  expect_true(file.symlink(input, soft))
  first <- file.path(directory, "first.tif")
  second <- file.path(directory, "second.tif")
  writeBin(charToRaw("an existing raster"), first)
  expect_true(file.link(first, second))
  before <- tools::md5sum(c(input, first))
  contents <- list.files(directory)

  for (output in c(hard, soft))
  {
    report <- pipeline_plan(write_las(output), on = input)
    expect_plan_error(report, "output_overwrites_input")
    expect_identical(plan_diagnostics(report, "output_overwrites_input")[[1]]$input, input)
  }
  report <- pipeline_plan(rasterize(1, "max", ofile = first) + rasterize(1, "min", ofile = second),
                          on = input)
  expect_plan_error(report, "output_collision")
  expect_match(plan_diagnostics(report, "output_collision")[[1]]$message, "filesystem alias")

  # Existing outputs that are different files are only warned about, however many there are
  tiles <- file.path(directory, sprintf("tile_%02d.las", 1:40))
  for (tile in tiles) expect_true(file.copy(plan_fixture(), tile))
  for (tile in tiles) writeBin(raw(1), sub("tile_", "copy_tile_", tile))
  report <- pipeline_plan(write_las(file.path(directory, "copy_*.las")), on = tiles)
  expect_identical(report$status, "valid")
  expect_length(plan_diagnostics(report, "output_exists", "warning"), 40L)
  unlink(list.files(directory, "tile_", full.names = TRUE))

  expect_identical(tools::md5sum(c(input, first)), before)
  expect_identical(list.files(directory), contents)
})

test_that("the stage constructors emit no stage and no option the planner has no model for",
{
  # A new argument of a stage reaches the planner as an option it has no model for. This fails
  # until the model of the stage accounts for it, or the stage is planned as unassessed on purpose.
  input <- plan_fixture()
  dtm <- tempfile(fileext = ".tif")
  on.exit(unlink(dtm), add = TRUE)
  exec(rasterize(1, "max", ofile = dtm), on = input, ncores = sequential())
  chm <- rasterize(1, "max")
  tops <- local_maximum(3)
  mesh <- triangulate()
  window <- function(z) { z * 0.1 + 2 }
  pipelines <- list(
    add_extrabytes("double", "HAG", "Height above ground"), add_rgb(), rasterize(2, mean(Z)),
    callback(function(data) data), classify_with_sor(), classify_with_ipf(), classify_with_ivf(),
    classify_with_csf(), classify_with_ptd(), geometry_features(8, 0, "a"),
    delete_points(keep_z_above(1)), edit_attribute(attribute = "Classification", value = 2),
    filter_with_grid(2), chm + focal(chm, 3), hulls(), mesh + hulls(mesh), info(),
    keep_attributes("Intensity"), keep_latest(), load_raster(dtm), load_matrix(diag(4)), tops,
    local_maximum(window), chm + local_maximum_raster(chm, 3), multichm(), multichm(ws = window),
    tops + lasR:::neighborhood_metrics(tops, "z_mean"), lasR:::nothing(), chm + pit_fill(chm),
    chm + tops + random_walker(chm, tops), mesh + rasterize(1, mesh), rasterize(c(1, 3), "z_mean"),
    reader(), reader_circles(1, 1, 1), reader_rectangles(0, 0, 1, 1),
    reader_polygons("POLYGON((0 0,0 1,1 1,1 0,0 0))"), chm + tops + region_growing(chm, tops),
    remove_attribute("Intensity"), remove_attributes("Intensity"), remove_rgb(), set_crs(2154),
    set_crs("EPSG:2154"), transform_crs(2154), transform_crs("EPSG:2154"), sampling_voxel(),
    sampling_pixel(), sampling_poisson(), stop_if_outside(0, 0, 1, 1), stop_if_chunk_id_below(1),
    sort_points(), spikefree(), summarise(), summarise(metrics = "z_mean"),
    mesh + transform_with(mesh), write_las(), write_las(version = 4, pdrf = 6), write_copc(),
    write_pcd(), write_vpc(tempfile(fileext = ".vpc")), write_lax(), lasR:::.APISTAGES$xptr())
  seen <- character()
  for (pipeline in pipelines)
  {
    # Without inputs: only the declaration is looked at
    report <- pipeline_plan(pipeline)
    expect_identical(report$status, "incomplete")
    expect_length(plan_diagnostics(report, "unmodeled_stage"), 0L)
    expect_length(plan_diagnostics(report, "unmodeled_option"), 0L)
    seen <- union(seen, vapply(report$stages, function(x) x$name, character(1)))
  }
  # Every registered stage has a constructor above, but the catalog the inputs are given through
  # and the legacy keep_attributes name
  expect_setequal(setdiff(lasR:::.APITEST$registered_stages(), seen), c("build_catalog", "keep_attributes"))

  # The catalogs and readers of the in-memory inputs
  cloud <- read_cloud(input, progress = FALSE)
  points <- data.frame(X = c(0, 1, 2), Y = c(0, 1, 2), Z = c(1, 2, 3))
  for (on in list(input, cloud, points))
  {
    report <- pipeline_plan(summarise(), on = on)
    expect_length(plan_diagnostics(report, "unmodeled_option"), 0L)
  }
})

test_that("tiles that only differ by the quantization of their coordinates are one layout",
{
  # Same attributes, another scale and offset for X, Y and Z: the readers requantize those
  inputs <- c(plan_fixture(), plan_fixture("Megaplot.las"))
  report <- pipeline_plan(summarise(), on = inputs)
  expect_identical(report$status, "valid")
  expect_false(identical(report$inputs[[1]]$attributes[[2]]$offset, report$inputs[[2]]$attributes[[2]]$offset))
  expect_length(plan_diagnostics(report, "schema_variation"), 0L)

  # Another set of attributes still is a variation
  directory <- plan_directory()
  on.exit(unlink(directory, recursive = TRUE), add = TRUE)
  enriched <- file.path(directory, "enriched.las")
  exec(add_extrabytes("double", "HAG", "Height above ground") + write_las(enriched),
       on = plan_fixture(), ncores = sequential())
  report <- pipeline_plan(summarise(), on = c(plan_fixture(), enriched))
  expect_identical(report$status, "valid")
  expect_length(plan_diagnostics(report, "schema_variation", "warning"), 1L)
})

test_that("a data.frame read through a query participates in its plan",
{
  points <- expand.grid(X = seq(0.5, 7.5, by = 1), Y = seq(0.5, 7.5, by = 1))
  points$Z <- 1
  report <- pipeline_plan(reader_circles(4, 4, 2) + summarise(), on = points)
  expect_false(identical(report$status, "invalid"))
  expect_length(report$chunks, 1L)
  expect_true(report$inputs[[1]]$participates)
  report <- pipeline_plan(summarise(), on = points)
  expect_true(report$inputs[[1]]$participates)
})

test_that("the options of the experimental COPC writer change a plan only when the writer is on",
{
  f <- system.file("extdata", "Example.las", package = "lasR")
  dir <- tempfile("lasr-plan-copc-")
  dir.create(dir)
  on.exit(unlink(dir, recursive = TRUE), add = TRUE)

  # write_las() and write_copc() write `experimental_writer` in every configuration, and write_copc()
  # the depth its experimental writer may add: with the writer off they change nothing, and the plan
  # is the plan of the writer
  for (stage in list(write_las(file.path(dir, "*.las")), write_copc(file.path(dir, "*.copc.laz"))))
  {
    report <- pipeline_plan(stage, on = f)
    expect_identical(report$status, "valid")
    expect_length(plan_diagnostics(report, "unmodeled_option"), 0L)
  }

  # With the writer on, the planner has no model for it: it says so once, whatever other options of
  # the writer are given, and the plan is incomplete. Nothing is written
  stage <- write_copc(file.path(dir, "*.copc.laz"), experimental_writer = TRUE, max_points_per_chunk = 100000)
  report <- pipeline_plan(stage, on = f)
  expect_identical(report$status, "incomplete")
  options <- plan_diagnostics(report, "unmodeled_option", "deferred")
  expect_length(options, 1L)
  expect_identical(options[[1]]$option, "experimental_writer")
  expect_length(list.files(dir), 0L)
})
