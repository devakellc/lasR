checkpoint_fixture <- function(n = 3L)
{
  root <- tempfile("checkpoint-")
  dir.create(root)
  dir.create(file.path(root, "input"))
  dir.create(file.path(root, "output"))
  files <- file.path(root, "input", paste0("tile", seq_len(n), ".las"))
  source <- system.file("extdata", "Example.las", package = "lasR")
  for (file in files) file.copy(source, file)
  list(root = root, files = files, state = file.path(root, "state"),
       output = file.path(root, "output", "*.las"))
}

checkpoint_exec <- function(pipeline, f, resume = FALSE, ...)
{
  exec(pipeline, on = f$files, checkpoint = f$state, resume = resume,
       ncores = sequential(), noread = TRUE, ...)
}

test_that("a rebuilt pipeline resumes with complete ordered file results", {
  f <- checkpoint_fixture()
  on.exit(unlink(f$root, recursive = TRUE))
  first <- checkpoint_exec(write_las(f$output), f)
  expect_equal(basename(first), paste0("tile", 1:3, ".las"))
  stamps <- file.info(first)$mtime
  expect_length(list.files(file.path(f$state, "completed")), 3L)
  # Constructors generate new UIDs: these must not invalidate a resume.
  resumed <- checkpoint_exec(write_las(f$output), f, TRUE)
  expect_identical(resumed, first)
  expect_identical(file.info(first)$mtime, stamps)
  expect_error(checkpoint_exec(write_las(f$output), f), "already exists")
})

test_that("missing and modified outputs are recomputed, intact ones are reused", {
  f <- checkpoint_fixture()
  on.exit(unlink(f$root, recursive = TRUE))
  first <- checkpoint_exec(write_las(f$output), f)
  expected <- unname(tools::md5sum(first))
  untouched <- file.info(first[1])$mtime
  unlink(first[2])
  writeBin(as.raw(1:20), first[3])
  resumed <- checkpoint_exec(write_las(f$output), f, TRUE)
  expect_identical(resumed, first)
  expect_equal(unname(tools::md5sum(resumed)), expected)
  expect_identical(file.info(first[1])$mtime, untouched)
})

test_that("changed input contents and pipeline settings cannot reuse a job", {
  f <- checkpoint_fixture()
  on.exit(unlink(f$root, recursive = TRUE))
  first <- checkpoint_exec(write_las(f$output), f)
  original <- tools::md5sum(first)
  expect_error(checkpoint_exec(reader("Z > 1") + write_las(f$output), f, TRUE),
               "inputs, pipeline, chunk plan or processing settings changed", fixed = TRUE)
  stamp <- file.info(f$files[1])$mtime
  size <- file.info(f$files[1])$size
  con <- file(f$files[1], "r+b")
  seek(con, size - 1, rw = "write")
  writeBin(as.raw(17), con)
  close(con)
  Sys.setFileTime(f$files[1], stamp)
  expect_error(checkpoint_exec(write_las(f$output), f, TRUE), "inputs, pipeline")
  expect_identical(tools::md5sum(first), original)
})

test_that("unsupported pipelines fail before creating any output", {
  f <- checkpoint_fixture()
  on.exit(unlink(f$root, recursive = TRUE))
  merged <- file.path(f$root, "merged.tif")
  expect_error(checkpoint_exec(rasterize(1, "max", ofile = merged), f), "every output needs")
  expect_false(file.exists(merged))
  expect_error(checkpoint_exec(summarise() + write_las(f$output), f), "summarise.*not supported")
  expect_error(checkpoint_exec(callback(function(x) x) + write_las(f$output), f), "callback.*not supported")
  expect_error(checkpoint_exec(local_maximum(3) + write_las(f$output), f), "local_maximum.*not supported")
  expect_error(checkpoint_exec(sampling_voxel(1) + write_las(f$output), f), "sampling_voxel.*not supported")
  expect_error(checkpoint_exec(write_las(f$output) + write_las(f$output), f), "output collision")
  expect_false(dir.exists(f$state))
  expect_error(exec(write_las(f$output), on = f$files, resume = TRUE), "requires a checkpoint")
})

test_that("input files and pre-existing outputs are never overwritten on a fresh run", {
  f <- checkpoint_fixture()
  on.exit(unlink(f$root, recursive = TRUE))
  original <- tools::md5sum(f$files)
  expect_error(checkpoint_exec(write_las(file.path(f$root, "input", "*.las")), f), "collides with an input")
  expect_identical(tools::md5sum(f$files), original)
  occupied <- file.path(f$root, "output", "tile2.las")
  writeLines("user data", occupied)
  expect_error(checkpoint_exec(write_las(f$output), f), "output already exists")
  expect_equal(readLines(occupied), "user data")
  expect_false(file.exists(file.path(f$root, "output", "tile1.las")))
})

test_that("empty point chunks have durable receipts without invented files", {
  f <- checkpoint_fixture()
  on.exit(unlink(f$root, recursive = TRUE))
  pipeline <- reader("Z > 100000") + write_las(f$output)
  expect_null(checkpoint_exec(pipeline, f))
  expect_length(list.files(file.path(f$state, "completed")), 3L)
  expect_null(checkpoint_exec(pipeline, f, TRUE))
  expect_length(list.files(file.path(f$root, "output")), 0L)
})

test_that("GeoTIFFs and multiple writers are closed and restored across resumes", {
  skip_if_not_installed("terra")
  f <- checkpoint_fixture()
  on.exit(unlink(f$root, recursive = TRUE))
  raster <- file.path(f$root, "output", "*_height.tif")
  make_pipeline <- function() rasterize(2, "max", ofile = raster) + write_las(f$output)
  first <- checkpoint_exec(make_pipeline(), f)
  expect_length(first$rasterize, 3L)
  expect_length(first$write_las, 3L)
  values <- lapply(first$rasterize, function(path) terra::values(terra::rast(path)))
  resumed <- checkpoint_exec(make_pipeline(), f, TRUE)
  expect_identical(resumed, first)
  expect_equal(lapply(resumed$rasterize, function(path) terra::values(terra::rast(path))), values)
})

test_that("concurrent chunks return the same paths and point contents on resume", {
  skip_if_not(has_omp_support())
  f <- checkpoint_fixture(5L)
  on.exit(unlink(f$root, recursive = TRUE))
  run <- function(resume) exec(write_las(f$output), on = f$files,
    checkpoint = f$state, resume = resume, ncores = concurrent_files(2), noread = TRUE)
  first <- run(FALSE)
  expect_equal(basename(first), paste0("tile", 1:5, ".las"))
  checksums <- tools::md5sum(first)
  unlink(first[3])
  expect_identical(run(TRUE), first)
  expect_identical(tools::md5sum(first), checksums)
})

test_that("malformed completion metadata fails without overwriting outputs", {
  f <- checkpoint_fixture()
  on.exit(unlink(f$root, recursive = TRUE))
  first <- checkpoint_exec(write_las(f$output), f)
  original <- tools::md5sum(first)
  writeLines("broken", file.path(f$state, "completed", "0.json"))
  expect_error(checkpoint_exec(write_las(f$output), f, TRUE), "invalid or unreadable metadata")
  expect_identical(tools::md5sum(first), original)
})

test_that("logs cannot truncate an input through a hard-link alias", {
  f <- checkpoint_fixture(1L)
  on.exit(unlink(f$root, recursive = TRUE))
  alias <- file.path(f$root, "progress.txt")
  skip_if_not(suppressWarnings(file.link(f$files[1], alias)))
  original <- tools::md5sum(f$files)
  expect_error(checkpoint_exec(write_las(f$output), f, progress_file = alias),
               "log path collides")
  expect_identical(tools::md5sum(f$files), original)
  expect_false(dir.exists(f$state))
})

test_that("folder inputs cannot grow from the job's own outputs", {
  f <- checkpoint_fixture()
  on.exit(unlink(f$root, recursive = TRUE))
  folder <- dirname(f$files[1])
  expect_error(exec(write_las(file.path(folder, "*_processed.las")), on = folder,
                    checkpoint = f$state), "outside input directories")
  expect_false(dir.exists(f$state))
})

test_that("missing checkpoint metadata fails before rewriting outputs", {
  f <- checkpoint_fixture(1L)
  on.exit(unlink(f$root, recursive = TRUE))
  first <- checkpoint_exec(write_las(f$output), f)
  stamp <- file.info(first)$mtime
  unlink(file.path(f$state, "completed"), recursive = TRUE)
  expect_error(checkpoint_exec(write_las(f$output), f, TRUE), "missing completion directory")
  expect_identical(file.info(first)$mtime, stamp)
})

test_that("buffered queries and connected stages match uninterrupted execution", {
  skip_if_not_installed("terra")
  f <- checkpoint_fixture(1L)
  on.exit(unlink(f$root, recursive = TRUE))
  ground <- expand.grid(X = seq(-2, 10, 0.5), Y = seq(-2, 10, 0.5))
  ground$Z <- 10
  ground$Classification <- 2L
  canopy <- ground
  canopy$Z <- canopy$Z + 10
  canopy$Classification <- 5L
  exec(write_las(f$files[1]), on = rbind(ground, canopy))
  reference <- file.path(f$root, "reference")
  dir.create(reference)
  make_pipeline <- function(folder) {
    terrain <- rasterize(1, "min", ofile = "")
    reader_rectangles(c(0, 4), c(0, 0), c(4, 8), c(8, 8)) + terrain +
      transform_with(terrain, bilinear = FALSE) +
      rasterize(1, "max", ofile = file.path(folder, "*.tif")) +
      write_las(file.path(folder, "*.las"))
  }
  expected <- exec(make_pipeline(reference), on = f$files, buffer = 1, noread = TRUE)
  run <- function(resume = FALSE) exec(make_pipeline(dirname(f$output)), on = f$files,
    buffer = 1, checkpoint = f$state, resume = resume, noread = TRUE)
  actual <- run()
  expect_length(actual$write_las, 2L)
  raster_values <- function(paths) lapply(paths, function(p) terra::values(terra::rast(p)))
  expect_equal(raster_values(actual$rasterize), raster_values(expected$rasterize))
  get_points <- function(paths) lapply(paths, function(p)
    exec(callback(function(data) data, no_las_update = TRUE), on = p))
  expect_equal(get_points(actual$write_las), get_points(expected$write_las))
  # Losing one writer invalidates the whole chunk, including its other output.
  unlink(actual$rasterize[2])
  expect_identical(run(TRUE), actual)
  expect_equal(raster_values(actual$rasterize), raster_values(expected$rasterize))
  expect_equal(get_points(actual$write_las), get_points(expected$write_las))
})

# The chunks of a fresh run are sized on the memory the process may use, which a test cannot
# change. This starts the run as if the process had `memory` bytes.
checkpoint_exec_with_memory <- function(pipeline, f, memory)
{
  with <- lasR:::parse_options(f$files, NULL, checkpoint = f$state, ncores = sequential(),
                               noread = TRUE)
  config <- lasR:::.APIOPERATIONS$generate_json(pipeline, normalizePath(f$files), with)
  ans <- lasR:::.APITEST$cpp_test_checkpoint_memory(config, memory)
  Filter(Negate(is.null), ans)[[1]]
}

test_that("a resume rebuilds the chunks of the first run whatever memory it finds", {
  f <- checkpoint_fixture(1L)
  on.exit(unlink(f$root, recursive = TRUE))
  file.copy(system.file("extdata", "MixedConifer.las", package = "lasR"), f$files[1], overwrite = TRUE)
  # One rectangle over the whole file, and a stage that holds the points: without a chunk size
  # the rectangle is tiled to fit the memory.
  make_pipeline <- function(output)
    reader_rectangles(481260, 3812921, 481350, 3813011) + sort_points() + write_las(output)

  # With the memory of this machine the rectangle is one chunk.
  reference <- file.path(f$root, "reference")
  dir.create(reference)
  whole <- exec(make_pipeline(file.path(reference, "*.las")), on = f$files, checkpoint = paste0(f$state, "-reference"),
                ncores = sequential(), noread = TRUE)
  expect_length(whole, 1L)

  # With 2 MB it is several, each with its own output file.
  first <- checkpoint_exec_with_memory(make_pipeline(f$output), f, 2e6)
  expect_gt(length(first), 1L)
  expect_length(list.files(file.path(f$state, "completed")), length(first))
  checksums <- tools::md5sum(first)
  stamps <- file.info(first)$mtime

  # The resume finds the memory of this machine and must plan the chunks of the first run all the
  # same: it reuses those that are intact and computes the missing one again, identically.
  unlink(first[2])
  resumed <- exec(make_pipeline(f$output), on = f$files, checkpoint = f$state, resume = TRUE,
                  ncores = sequential(), noread = TRUE)
  expect_identical(resumed, first)
  expect_identical(tools::md5sum(resumed), checksums)
  expect_identical(file.info(first[-2])$mtime, stamps[-2])
  expect_length(list.files(file.path(f$state, "completed")), length(first))
})

test_that("remote inputs and EPT endpoints are refused before anything is created", {
  f <- checkpoint_fixture(1L)
  on.exit(unlink(f$root, recursive = TRUE))
  run <- function(on) exec(write_las(f$output), on = on, checkpoint = f$state,
                           ncores = sequential(), noread = TRUE)
  # Refused on their name: nothing is fetched.
  expect_error(run("https://example.invalid/tiles/tile.copc.laz"), "only local files are supported")
  expect_error(run("https://example.invalid/entwine/ept.json"), "only local files are supported")
  expect_error(run("/vsicurl/https://example.invalid/tiles/tile.laz"), "only local files are supported")
  expect_error(run(c(f$files, "https://example.invalid/entwine/ept.json")), "only local files are supported")
  dir.create(file.path(f$root, "entwine"))
  ept <- file.path(f$root, "entwine", "ept.json")
  writeLines("{}", ept)
  expect_error(run(ept), "EPT endpoints are not supported")
  expect_error(run(c(f$files, ept)), "EPT endpoints are not supported")
  expect_false(dir.exists(f$state))
  expect_length(list.files(dirname(f$output)), 0L)
})

test_that("an input that cannot be read fails the job instead of being left out of it", {
  f <- checkpoint_fixture(2L)
  on.exit(unlink(f$root, recursive = TRUE))
  broken <- file.path(dirname(f$files[1]), "tile3.las")
  writeBin(as.raw(rep(1:50, 20)), broken)
  f$files <- c(f$files, broken)
  # Without a checkpoint the file is left out with a warning and the others are processed.
  reference <- file.path(f$root, "reference")
  dir.create(reference)
  expect_length(suppressWarnings(exec(write_las(file.path(reference, "*.las")), on = f$files,
                                      ncores = sequential(), noread = TRUE)), 2L)
  expect_error(checkpoint_exec(write_las(f$output), f), "input cannot be read.*tile3")
  expect_false(dir.exists(f$state))
  expect_length(list.files(dirname(f$output)), 0L)
})

test_that("an area of interest is clipped the same with a checkpoint and across a resume", {
  f <- checkpoint_fixture(1L)
  on.exit(unlink(f$root, recursive = TRUE))
  file.copy(system.file("extdata", "MixedConifer.las", package = "lasR"), f$files[1], overwrite = TRUE)
  # Two parts: a square and a triangle, which is less than its bounding box.
  aoi <- paste0("MULTIPOLYGON(((481270 3812930, 481300 3812930, 481300 3812960, 481270 3812960, 481270 3812930)), ",
                "((481310 3812970, 481340 3812970, 481310 3813000, 481310 3812970)))")
  make_pipeline <- function(folder)
    reader_polygons(aoi) + rasterize(2, "max", ofile = file.path(folder, "*.tif")) +
      write_las(file.path(folder, "*.las"))
  reference <- file.path(f$root, "reference")
  dir.create(reference)
  expected <- exec(make_pipeline(reference), on = f$files, ncores = sequential(), noread = TRUE)
  run <- function(resume = FALSE) exec(make_pipeline(dirname(f$output)), on = f$files,
    checkpoint = f$state, resume = resume, ncores = sequential(), noread = TRUE)
  actual <- run()
  expect_length(actual$write_las, 2L)
  expect_length(actual$rasterize, 2L)
  expect_equal(basename(actual$write_las), basename(expected$write_las))
  expect_equal(unname(tools::md5sum(actual$write_las)), unname(tools::md5sum(expected$write_las)))
  expect_equal(unname(tools::md5sum(actual$rasterize)), unname(tools::md5sum(expected$rasterize)))
  # The triangle holds fewer points than the rectangle that bounds it.
  count <- function(path) nrow(exec(callback(function(data) data, no_las_update = TRUE), on = path))
  box <- exec(reader_rectangles(481310, 3812970, 481340, 3813000) + write_las(file.path(reference, "box_*.las")),
              on = f$files, ncores = sequential(), noread = TRUE)
  expect_lt(count(actual$write_las[2]), count(box))
  unlink(actual$write_las[2])
  expect_identical(run(TRUE), actual)
  expect_equal(unname(tools::md5sum(actual$write_las)), unname(tools::md5sum(expected$write_las)))
  expect_error(exec(reader_polygons(sub("481340 3812970", "481339 3812970", aoi)) +
                      rasterize(2, "max", ofile = file.path(dirname(f$output), "*.tif")) +
                      write_las(f$output), on = f$files, checkpoint = f$state, resume = TRUE,
                    ncores = sequential(), noread = TRUE), "inputs, pipeline")
})

test_that("the stages devakellc added are supported or refused with a reason", {
  f <- checkpoint_fixture(1L)
  on.exit(unlink(f$root, recursive = TRUE))
  gpkg <- file.path(f$root, "output", "*.gpkg")
  tif <- file.path(f$root, "output", "*.tif")
  expect_error(checkpoint_exec(multichm(ofile = gpkg) + write_las(f$output), f),
               "multichm.*not supported.*numbers the trees")
  expect_error(checkpoint_exec(local_maximum(3, ofile = gpkg) + write_las(f$output), f),
               "local_maximum.*not supported.*numbers the trees")
  chm <- rasterize(1, "max", ofile = "")
  trees <- multichm(ofile = gpkg)
  expect_error(checkpoint_exec(chm + random_walker(chm, trees, ofile = tif) + write_las(f$output), f),
               "random_walker.*not supported.*tree numbers")
  expect_error(checkpoint_exec(transform_crs(4326) + write_las(f$output), f),
               "transform_crs.*not supported.*PROJ")
  expect_false(dir.exists(f$state))
  expect_length(list.files(dirname(f$output)), 0L)

  # keep_latest() keeps nothing from one chunk to the next.
  reference <- file.path(f$root, "reference")
  dir.create(reference)
  expected <- exec(keep_latest(res = 2) + write_las(file.path(reference, "*.las")), on = f$files,
                   ncores = sequential(), noread = TRUE)
  first <- checkpoint_exec(keep_latest(res = 2) + write_las(f$output), f)
  expect_equal(unname(tools::md5sum(first)), unname(tools::md5sum(expected)))
  expect_identical(checkpoint_exec(keep_latest(res = 2) + write_las(f$output), f, TRUE), first)
})

test_that("the messages of the worker threads are printed before a checkpointed run returns", {
  skip_if_not(has_omp_support())
  f <- checkpoint_fixture(6L)
  on.exit(unlink(f$root, recursive = TRUE))
  # keep_latest() warns about the GPS week time of this file, once per chunk and from the thread
  # that processes the chunk. Only the main thread prints: the others queue.
  printed <- capture.output(
    files <- exec(keep_latest(res = 2) + write_las(f$output), on = f$files, checkpoint = f$state,
                  ncores = concurrent_files(3), noread = TRUE),
    type = "message")
  expect_length(files, 6L)
  expect_equal(sum(grepl("keep_latest: GPS week time", printed)), 6L)
})
