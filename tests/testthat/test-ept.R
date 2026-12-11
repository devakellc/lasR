test_that("EPT local read matches LAS source",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  las <- system.file("extdata", "Topography.las", package = "lasR")

  ofile <- paste0(tempdir(), "/ept_full.las")
  exec(reader() + write_las(ofile), on = ept)
  full <- exec(reader() + summarise(), on = ofile)
  las_full <- exec(reader() + summarise(), on = las)
  expect_equal(full$npoints, las_full$npoints)
})

test_that("EPT spatial query fetches only needed tiles",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  las <- system.file("extdata", "Topography.las", package = "lasR")

  # A query returns the points inside the rectangle and no others. The EPT re-encoding quantizes the
  # coordinates, so a few points sitting on the boundary land on either side of it.
  ofile <- paste0(tempdir(), "/ept_bl.las")
  exec(reader_rectangles(273360, 5274360, 273490, 5274490) + write_las(ofile), on = ept)
  quad <- exec(reader() + summarise(), on = ofile)
  ref <- exec(reader_rectangles(273360, 5274360, 273490, 5274490) + summarise(), on = las)
  expect_lt(abs(quad$npoints - ref$npoints), 10)

  ofile2 <- paste0(tempdir(), "/ept_tr.las")
  exec(reader_rectangles(273510, 5274510, 273640, 5274640) + write_las(ofile2), on = ept)
  quad2 <- exec(reader() + summarise(), on = ofile2)
  ref2 <- exec(reader_rectangles(273510, 5274510, 273640, 5274640) + summarise(), on = las)
  expect_lt(abs(quad2$npoints - ref2$npoints), 10)

  # an order of magnitude below the endpoint: only the tiles the rectangles touch were fetched
  full <- exec(reader() + summarise(), on = ept)
  expect_lt(quad$npoints + quad2$npoints, full$npoints / 3)
})

test_that("EPT reader detects non-laszip dataType",
{
  ept_dir <- file.path(tempdir(), "ept-bad")
  dir.create(ept_dir, showWarnings = FALSE)

  writeLines('{"bounds":[0,0,0,10,10,10],"boundsConforming":[0,0,0,10,10,10],"dataType":"binary","hierarchyType":"json","schema":[{"name":"X","type":"signed","size":4}],"span":128}',
    file.path(ept_dir, "ept.json"))

  expect_error(
    exec(reader(), on = file.path(ept_dir, "ept.json")),
    "laszip"
  )
})

test_that("EPT pipeline integration works",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")

  ofile <- paste0(tempdir(), "/ept_raster.tif")
  pipeline <- reader() + rasterize(5, "zmax", ofile = ofile)
  ans <- exec(pipeline, on = ept)

  expect_true(file.exists(ofile))
})

test_that("EPT depth filtering works",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")

  # Test data has no 0-0-0-0 tile (hierarchy starts at depth 1), so depth=0
  # yields zero points and must not hang.
  d0 <- exec(reader(depth = 0) + summarise(), on = ept)
  full <- exec(reader() + summarise(), on = ept)

  expect_equal(d0$npoints, 0)
  expect_gt(full$npoints, 0)
})

test_that("Several EPT endpoints are read together",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")

  one <- exec(reader() + summarise(), on = ept)
  two <- exec(reader() + summarise(), on = c(ept, ept))

  # the same endpoint twice covers the same ground twice, as a duplicated file does
  expect_equal(two$npoints, 2 * one$npoints)
})

test_that("Several EPT endpoints are read together under a query",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")

  query <- reader_rectangles(273360, 5274360, 273490, 5274490)
  one <- exec(query + summarise(), on = ept)
  two <- exec(query + summarise(), on = c(ept, ept))

  expect_equal(two$npoints, 2 * one$npoints)
})

test_that("a LAS file and an EPT endpoint are read together",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")

  # a LAS written from the EPT inherits its scale and offset, so the two agree
  las <- tempfile(fileext = ".las")
  exec(reader() + write_las(las), on = ept, noread = TRUE)

  query <- reader_rectangles(273360, 5274360, 273490, 5274490)
  one <- exec(query + summarise(), on = ept)
  two <- exec(query + summarise(), on = c(ept, las))

  expect_equal(two$npoints, 2 * one$npoints)
})

test_that("sources that disagree on scale or offset are read together",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  las <- system.file("extdata", "Topography.las", package = "lasR")

  query <- reader_rectangles(273360, 5274360, 273490, 5274490)
  one <- exec(query + summarise(), on = ept)
  one_las <- exec(query + summarise(), on = las)

  # the second source is requantized onto the first one's scale and offset, so a few points sitting on
  # the boundary of the rectangle can land on either side of it
  two <- exec(query + summarise(), on = c(ept, las))
  expect_lt(abs(two$npoints - (one$npoints + one_las$npoints)), 10)
})

test_that("an area of interest prunes the EPT octree traversal",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  las <- system.file("extdata", "Topography.las", package = "lasR")

  aoi <- paste0("POLYGON((273357 5274357, 273500 5274357, 273500 5274500, 273643 5274500, ",
                "273643 5274643, 273357 5274643, 273357 5274357))")

  # the area of interest clips the EPT read exactly like the LAS read of the same data
  ofile <- paste0(tempdir(), "/ept_aoi.las")
  exec(reader(aoi = aoi) + write_las(ofile), on = ept)
  from_ept <- exec(reader() + summarise(), on = ofile)

  ofile2 <- paste0(tempdir(), "/las_aoi.las")
  exec(reader(aoi = aoi) + write_las(ofile2), on = las)
  from_las <- exec(reader() + summarise(), on = ofile2)

  expect_equal(from_ept$npoints, from_las$npoints)
  expect_equal(from_ept$npoints, 53153)

  # The four depth 1 nodes split the cube at x = 273500 and y = 5274500. This area of interest
  # excludes the south east node with a margin, so its 20250 points are never downloaded. The count
  # differs from the LAS by two points sitting on the boundary: the EPT re-encoding quantizes the
  # coordinates differently
  aoi <- paste0("POLYGON((273357 5274357, 273480 5274357, 273480 5274520, 273643 5274520, ",
                "273643 5274643, 273357 5274643, 273357 5274357))")

  ofile3 <- paste0(tempdir(), "/ept_aoi_pruned.las")
  exec(reader(aoi = aoi) + write_las(ofile3), on = ept)
  pruned <- exec(reader() + summarise(), on = ofile3)
  expect_equal(pruned$npoints, 46946)

  # an area of interest inside the north east node alone
  aoi <- "POLYGON((273560 5274560, 273620 5274560, 273620 5274620, 273560 5274620, 273560 5274560))"

  ofile4 <- paste0(tempdir(), "/ept_aoi_one_node.las")
  exec(reader(aoi = aoi) + write_las(ofile4), on = ept)
  one_node <- exec(reader() + summarise(), on = ofile4)
  expect_equal(one_node$npoints, 4474)
})

test_that("an EPT tile that cannot be read is an error that names it",
{
  # Every tile is broken and the hierarchy has a second page. The reader used to try every tile
  # and every page (all of a remote hierarchy) before an error that named none of them
  src <- system.file("extdata", "ept-test-multi", package = "lasR")
  d <- tempfile("ept_broken_")
  dir.create(d)
  file.copy(src, d, recursive = TRUE)
  ept <- file.path(d, "ept-test-multi")
  for (f in list.files(file.path(ept, "ept-data"), full.names = TRUE))
    writeLines(rep("this is not a LAZ file", 100), f)
  writeLines('{"1-0-0-0": 18806, "1-1-0-0": -1}', file.path(ept, "ept-hierarchy", "0-0-0-0.json"))
  writeLines('{"1-1-0-0": 20250}', file.path(ept, "ept-hierarchy", "1-1-0-0.json"))

  expect_error(suppressWarnings(exec(reader() + summarise(), on = file.path(ept, "ept.json"))), "cannot read the tile .*1-0-0-0\\.laz")
})

test_that("an EPT tile that ends early is an R error with every strategy, not a partial cloud",
{
  previous_strategy <- get_parallel_strategy()
  on.exit({
    unset_parallel_strategy()
    set_parallel_strategy(previous_strategy)
  }, add = TRUE)
  unset_parallel_strategy()

  src <- system.file("extdata", "ept-test-multi", package = "lasR")
  d <- tempfile("ept_truncated_")
  dir.create(d)
  file.copy(src, d, recursive = TRUE)
  ept <- file.path(d, "ept-test-multi", "ept.json")
  tile <- file.path(d, "ept-test-multi", "ept-data", "1-1-0-0.laz")
  size <- file.size(tile)
  con <- file(tile, "rb")
  bytes <- readBin(con, "raw", n = size)
  close(con)
  writeBin(bytes[seq_len(round(size * 0.7))], tile)

  las <- system.file("extdata", "Topography.las", package = "lasR")
  strategies <- list(sequential(), concurrent_points(2))
  if (has_omp_support()) strategies <- c(strategies, list(concurrent_files(2)))

  # The tile opens (its header is intact) and fails in the middle: the old LASlib ended it there
  # and the reader returned the other tiles only
  for (ncores in strategies)
  {
    expect_error(suppressWarnings(exec(reader() + summarise(), on = ept, ncores = ncores)), "1-1-0-0\\.laz")
    expect_error(suppressWarnings(exec(reader() + summarise(), on = c(las, ept), ncores = ncores)), "1-1-0-0\\.laz")
  }
})

ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")

test_that("EPT parallel full read equals serial full read",
{
  skip_if_not(has_omp_support())
  par <- with_strategy(concurrent_files(4), exec(reader() + summarise(), on = ept))
  ser <- with_strategy(sequential(), exec(reader() + summarise(), on = ept))
  expect_equal(par$npoints, ser$npoints)
  expect_equal(par$z_histogram, ser$z_histogram)
})

test_that("EPT parallel spatial query equals serial spatial query",
{
  skip_if_not(has_omp_support())
  q <- reader_rectangles(273360, 5274360, 273490, 5274490)
  par <- with_strategy(concurrent_files(4), exec(q + summarise(), on = ept))
  ser <- with_strategy(sequential(), exec(q + summarise(), on = ept))
  expect_equal(par$npoints, ser$npoints)
  expect_equal(par$z_histogram, ser$z_histogram)
})

test_that("EPT partition count scales and all partitions are strict",
{
  skip_if_not(has_omp_support())
  insp <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 16)
  expect_gt(insp$nchunks, 1)
  expect_true(all(insp$strict_clip))
  expect_true(insp$tiles_built)
})

test_that("EPT partitions stay inside conforming bounds",
{
  insp <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 16)
  cb <- insp$conf_bounds
  expect_true(all(insp$bbox[,1] >= cb[1] - 1e-9))
  expect_true(all(insp$bbox[,2] >= cb[2] - 1e-9))
  expect_true(all(insp$bbox[,3] <= cb[3] + 1e-9))
  expect_true(all(insp$bbox[,4] <= cb[4] + 1e-9))
})

test_that("EPT strict-clip core ownership is unique (no duplicates, no losses)",
{
  skip_if_not(has_omp_support())
  out_dir <- file.path(tempdir(), "ept-strict-clip")
  dir.create(out_dir, showWarnings = FALSE)
  on.exit(unlink(out_dir, recursive = TRUE), add = TRUE)
  ofiles <- file.path(out_dir, "*.las")

  old <- get_parallel_strategy()
  on.exit(if (is.null(old)) unset_parallel_strategy() else set_parallel_strategy(old), add = TRUE)
  set_parallel_strategy(concurrent_files(4))

  exec(reader() + write_las(ofiles), on = ept)
  written <- list.files(out_dir, pattern = "\\.las$", full.names = TRUE)
  # A templated writer makes one file per chunk, so the endpoint is not
  # partitioned and the layout matches sequential()
  expect_length(written, 1L)

  # Every source point is written exactly once
  total_par <- sum(sapply(written, function(f)
    exec(reader() + summarise(), on = f)$npoints))
  expect_equal(total_par, jsonlite::fromJSON(ept)$points)
})

test_that("EPT per-chunk templated outputs do not depend on the parallel strategy",
{
  skip_if_not(has_omp_support())
  old <- get_parallel_strategy()
  on.exit(if (is.null(old)) unset_parallel_strategy() else set_parallel_strategy(old), add = TRUE)

  # Runs `stage(dir)` after `read` under `strategy` and returns the files it
  # wrote (basenames) with their total number of points.
  run <- function(read, stage, strategy)
  {
    d <- tempfile("ept-template-")
    dir.create(d)
    on.exit(unlink(d, recursive = TRUE))
    set_parallel_strategy(strategy)
    exec(read + stage(d), on = ept)
    files <- sort(list.files(d))
    set_parallel_strategy(sequential())
    n <- sum(vapply(file.path(d, files), function(f)
      if (grepl("\\.las$", f)) exec(reader() + summarise(), on = f)$npoints else 0, numeric(1)))
    list(files = files, npoints = n)
  }

  las <- function(d) write_las(file.path(d, "*.las"))
  tif <- function(d) rasterize(5, "zmax", ofile = file.path(d, "*.tif"))
  aoi <- reader_rectangles(273360, 5274360, 273640, 5274640)

  # One rectangle AOI: one file named as under sequential()
  ser <- run(aoi, las, sequential())
  par <- run(aoi, las, concurrent_files(4))
  expect_length(ser$files, 1L)
  expect_equal(par$files, ser$files)
  expect_equal(par$npoints, ser$npoints)

  # Whole endpoint, no AOI
  ser <- run(reader(), las, sequential())
  par <- run(reader(), las, concurrent_files(4))
  expect_length(ser$files, 1L)
  expect_equal(par$files, ser$files)
  expect_equal(par$npoints, ser$npoints)

  # Templated raster output
  ser <- run(aoi, tif, sequential())
  par <- run(aoi, tif, concurrent_files(4))
  expect_length(ser$files, 1L)
  expect_equal(par$files, ser$files)
})

test_that("EPT explicit chunk override produces correct results",
{
  ans_chunked <- with_strategy(sequential(), exec(reader() + summarise(), on = ept, chunk = 100))
  ans_seq <- with_strategy(sequential(), exec(reader() + summarise(), on = ept))
  # Explicit `chunk` uses non-strict clipping (overlap-based), so a few
  # boundary points may be counted in more than one chunk. The override
  # must run successfully and yield a count within a small tolerance of
  # the serial total (the auto-partitioned path uses strict clipping and
  # is exact; that case is covered by other tests).
  expect_gte(ans_chunked$npoints, ans_seq$npoints)
  expect_lt(ans_chunked$npoints, ans_seq$npoints * 1.01)
})

test_that("EPT env-var validation falls back gracefully",
{
  skip_if_not(has_omp_support())
  # The C++ layer routes warnings through REprintf rather than R's
  # warning() mechanism (project-wide convention in src/LASRcore/print.cpp),
  # so we capture stderr instead of relying on expect_warning().
  on.exit(Sys.unsetenv("LASR_EPT_PARTITIONS"), add = TRUE)
  ser_npoints <- with_strategy(sequential(), exec(reader() + summarise(), on = ept))$npoints
  for (val in c("0", "-1", "foo", "99999")) {
    Sys.setenv(LASR_EPT_PARTITIONS = val)
    msg <- capture.output(
      ans <- with_strategy(concurrent_files(4), exec(reader() + summarise(), on = ept)),
      type = "message")
    expect_match(paste(msg, collapse = "\n"),
                 "LASR_EPT_PARTITIONS")
    expect_equal(ans$npoints, ser_npoints)
  }
})

test_that("EPT auto-partition gate matches all downgrade scenarios",
{
  gate <- lasR:::.APITEST$cpp_ept_should_auto_partition

  # Positive: EPT + parallelizable + no R callback + outer > 1 + no stage that can tell the chunks
  expect_true(gate("EPTF", TRUE, FALSE, 4, TRUE))

  # Downgrade A: pipeline not parallelizable
  expect_false(gate("EPTF", FALSE, FALSE, 4, TRUE))

  # Downgrade B: pipeline injects R code (use_rcapi)
  expect_false(gate("EPTF", TRUE, TRUE, 4, TRUE))

  # Downgrade C: only one outer thread requested
  expect_false(gate("EPTF", TRUE, FALSE, 1, TRUE))

  # Downgrade D: a stage whose result depends on the chunks (one file, row or feature per chunk)
  expect_false(gate("EPTF", TRUE, FALSE, 4, FALSE))

  # Format guard: non-EPT sources are not auto-partitioned
  expect_false(gate("LASF", TRUE, FALSE, 4, TRUE))
  expect_false(gate("PCDF", TRUE, FALSE, 4, TRUE))
})

test_that("EPT non-parallelizable pipeline still produces correct results",
{
  skip_if_not(has_omp_support())
  par <- with_strategy(concurrent_files(4), exec(reader() + callback(function(data) data, expose = "*"), on = ept))
  ser <- with_strategy(sequential(), exec(reader() + callback(function(data) data, expose = "*"), on = ept))
  expect_equal(length(par), length(ser))
})

# ----- Strict-clip boundary policy (spec §5 test 5) -----
#
# Direct unit tests of the per-point ownership predicate. cpp_strict_clip_decide
# returns 0=DROP, 1=CORE, 2=BUFFERED for a single (px, py) given the chunk
# extent, buffer, and catalog global max. This catches floating-point boundary
# bugs that integration tests can't easily reach because real-world point data
# rarely lands exactly on a partition midline.

DROP <- 0L; CORE <- 1L; BUFFERED <- 2L
decide <- function(px, py, xmin, xmax, ymin, ymax,
                   buffer = 0, catalog_xmax = xmax, catalog_ymax = ymax)
{
  lasR:::.APITEST$cpp_strict_clip_decide(
    px, py, xmin, xmax, ymin, ymax, buffer,
    catalog_xmax, catalog_ymax)
}

test_that("strict-clip: core, buffer-ring, and drop regions",
{
  # Chunk [0, 10] x [0, 10] with buffer = 2, NOT at global max.
  # Catalog extends to 100, 100 so xmax/ymax carve-out won't fire.
  expect_equal(decide(5,    5,   0, 10, 0, 10, 2, 100, 100), CORE)
  expect_equal(decide(11,   5,   0, 10, 0, 10, 2, 100, 100), BUFFERED)
  expect_equal(decide(11.9, 5,   0, 10, 0, 10, 2, 100, 100), BUFFERED)
  expect_equal(decide(12.1, 5,   0, 10, 0, 10, 2, 100, 100), DROP)
  expect_equal(decide(-1,   5,   0, 10, 0, 10, 2, 100, 100), BUFFERED)
  expect_equal(decide(-2.1, 5,   0, 10, 0, 10, 2, 100, 100), DROP)
})

test_that("strict-clip: half-open ownership at the right/top edge",
{
  # px == xmax but xmax != catalog_xmax → not the rightmost cell → BUFFERED.
  expect_equal(decide(10, 5, 0, 10, 0, 10, 2, 100, 100), BUFFERED)
  expect_equal(decide(5, 10, 0, 10, 0, 10, 2, 100, 100), BUFFERED)
})

test_that("strict-clip: global-max-inclusive carve-out keeps rightmost edge",
{
  # px == xmax AND xmax == catalog_xmax → the rightmost cell owns its outer edge.
  expect_equal(decide(10, 5, 0, 10, 0, 10, 2, 10, 100), CORE)
  expect_equal(decide(5, 10, 0, 10, 0, 10, 2, 100, 10), CORE)
  expect_equal(decide(10, 10, 0, 10, 0, 10, 2, 10, 10), CORE)
})

test_that("strict-clip: half-open at xmin includes the boundary",
{
  # px == xmin → owns_x = (px >= xmin) && (px < xmax) → CORE.
  # The left/bottom edge is closed; the right/top edge is open (unless global max).
  expect_equal(decide(0, 5, 0, 10, 0, 10, 2, 100, 100), CORE)
  expect_equal(decide(5, 0, 0, 10, 0, 10, 2, 100, 100), CORE)
})

test_that("strict-clip: shared midline owned by exactly one of two adjacent cells",
{
  # Cell A:  [0, 5)  x [0, 10]      (its xmax = 5, NOT at global max)
  # Cell B:  [5, 10] x [0, 10]      (its xmin = 5)
  # Catalog xmax = 10 → only Cell B is "rightmost" in x.
  # A point at exactly x = 5 must be CORE in Cell B and BUFFERED in Cell A.
  expect_equal(decide(5, 5,   0, 5,  0, 10, 2, 10, 10), BUFFERED)
  expect_equal(decide(5, 5,   5, 10, 0, 10, 2, 10, 10), CORE)
})

test_that("strict-clip: zero buffer collapses buffer ring to nothing",
{
  # With buffer = 0, the buffered extent equals the core extent. Any point
  # strictly outside [xmin, xmax]×[ymin, ymax] is DROP, never BUFFERED.
  expect_equal(decide(5,    5,   0, 10, 0, 10, 0, 100, 100), CORE)
  expect_equal(decide(10.1, 5,   0, 10, 0, 10, 0, 100, 100), DROP)
  expect_equal(decide(5,    -0.1, 0, 10, 0, 10, 0, 100, 100), DROP)
  # px == xmax (not global) → still inside buffered extent → BUFFERED.
  expect_equal(decide(10, 5, 0, 10, 0, 10, 0, 100, 100), BUFFERED)
})

# ----- Ownership contract: get_buffered() short-circuit (spec rev 5 test 10) -----
#
# The reader flags interior-boundary points BUFFERED via strict_clip_decide,
# but summary.cpp:36 / writelas.cpp:97 historically recomputed inside_buffer()
# geometrically (inclusive >), reaching the opposite verdict at the boundary.
# These tests pin the new contract: the flag wins; geometry is the fallback.

test_that("summary honors get_buffered() flag (boundary semantics)", {
  # Flag forces "in buffer" regardless of geometry.
  expect_true(lasR:::.APITEST$cpp_summary_buffer_decide(
    TRUE,  5, 5, 0, 0, 10, 10, FALSE))
  # No flag, inside core → "not in buffer".
  expect_false(lasR:::.APITEST$cpp_summary_buffer_decide(
    FALSE, 5, 5, 0, 0, 10, 10, FALSE))
  # No flag, on the inclusive xmax edge → geometric "not in buffer".
  expect_false(lasR:::.APITEST$cpp_summary_buffer_decide(
    FALSE, 10, 5, 0, 0, 10, 10, FALSE))
  # No flag, past xmax → "in buffer" via geometry.
  expect_true(lasR:::.APITEST$cpp_summary_buffer_decide(
    FALSE, 11, 5, 0, 0, 10, 10, FALSE))
  # Motivating bug: flag set, point on xmax (non-global) → flag wins over geometry.
  expect_true(lasR:::.APITEST$cpp_summary_buffer_decide(
    TRUE,  10, 5, 0, 0, 10, 10, FALSE))
  # No flag, past ymax → "in buffer" via Y-axis geometry.
  expect_true(lasR:::.APITEST$cpp_summary_buffer_decide(
    FALSE, 5, 11, 0, 0, 10, 10, FALSE))
  # Flag set, point on ymax (non-global) → flag wins over Y-axis geometry.
  expect_true(lasR:::.APITEST$cpp_summary_buffer_decide(
    TRUE,  5, 10, 0, 0, 10, 10, FALSE))
  # No flag, circular footprint, point outside inscribed circle but inside bbox → "in buffer".
  expect_true(lasR:::.APITEST$cpp_summary_buffer_decide(
    FALSE, 9, 9, 0, 0, 10, 10, TRUE))
  # Flag set, circular footprint, point inside circle → flag wins over geometry.
  expect_true(lasR:::.APITEST$cpp_summary_buffer_decide(
    TRUE,  5, 5, 0, 0, 10, 10, TRUE))
})

test_that("callback honors get_buffered() flag (boundary semantics)", {
  # Same shape as the summary/writelas pins: the reader-set BUFFERED
  # flag must drive callback's drop_buffer decision, otherwise the
  # post-callback "Update the LAS" loop would re-classify points
  # geometrically and miss strict-clipped boundary points.
  # Flag forces "in buffer" regardless of geometry.
  expect_true(lasR:::.APITEST$cpp_callback_buffer_decide(
    TRUE,  5, 5, 0, 0, 10, 10, FALSE))
  # No flag, inside core → "not in buffer".
  expect_false(lasR:::.APITEST$cpp_callback_buffer_decide(
    FALSE, 5, 5, 0, 0, 10, 10, FALSE))
  # No flag, on inclusive xmax edge → geometric "not in buffer".
  expect_false(lasR:::.APITEST$cpp_callback_buffer_decide(
    FALSE, 10, 5, 0, 0, 10, 10, FALSE))
  # No flag, past xmax → "in buffer" via geometry.
  expect_true(lasR:::.APITEST$cpp_callback_buffer_decide(
    FALSE, 11, 5, 0, 0, 10, 10, FALSE))
  # Motivating bug: flag set, point on xmax (non-global) → flag wins over geometry.
  expect_true(lasR:::.APITEST$cpp_callback_buffer_decide(
    TRUE,  10, 5, 0, 0, 10, 10, FALSE))
  # No flag, past ymax → "in buffer" via Y-axis geometry.
  expect_true(lasR:::.APITEST$cpp_callback_buffer_decide(
    FALSE, 5, 11, 0, 0, 10, 10, FALSE))
  # Flag set, point on ymax (non-global) → flag wins over Y-axis geometry.
  expect_true(lasR:::.APITEST$cpp_callback_buffer_decide(
    TRUE,  5, 10, 0, 0, 10, 10, FALSE))
  # No flag, circular footprint, point outside inscribed circle but inside bbox.
  expect_true(lasR:::.APITEST$cpp_callback_buffer_decide(
    FALSE, 9, 9, 0, 0, 10, 10, TRUE))
  # Flag set, circular footprint, point inside circle → flag wins.
  expect_true(lasR:::.APITEST$cpp_callback_buffer_decide(
    TRUE,  5, 5, 0, 0, 10, 10, TRUE))
})

test_that("writelas honors get_buffered() flag (boundary semantics)", {
  # Flag forces "drop" regardless of geometry.
  expect_false(lasR:::.APITEST$cpp_writelas_buffer_decide(
    TRUE,  5, 5, 0, 0, 10, 10, FALSE))
  # No flag, inside core → "write".
  expect_true(lasR:::.APITEST$cpp_writelas_buffer_decide(
    FALSE, 5, 5, 0, 0, 10, 10, FALSE))
  # No flag, on xmax edge → geometric "write" (inclusive).
  expect_true(lasR:::.APITEST$cpp_writelas_buffer_decide(
    FALSE, 10, 5, 0, 0, 10, 10, FALSE))
  # No flag, past xmax → "drop".
  expect_false(lasR:::.APITEST$cpp_writelas_buffer_decide(
    FALSE, 11, 5, 0, 0, 10, 10, FALSE))
  # Motivating bug: flag set, point on xmax (non-global) → flag forces drop over geometry.
  expect_false(lasR:::.APITEST$cpp_writelas_buffer_decide(
    TRUE,  10, 5, 0, 0, 10, 10, FALSE))
  # No flag, past ymax → "drop" via Y-axis geometry.
  expect_false(lasR:::.APITEST$cpp_writelas_buffer_decide(
    FALSE, 5, 11, 0, 0, 10, 10, FALSE))
  # Flag set, point on ymax (non-global) → flag forces drop over Y-axis geometry.
  expect_false(lasR:::.APITEST$cpp_writelas_buffer_decide(
    TRUE,  5, 10, 0, 0, 10, 10, FALSE))
  # No flag, circular footprint, point outside inscribed circle but inside bbox → "drop".
  expect_false(lasR:::.APITEST$cpp_writelas_buffer_decide(
    FALSE, 9, 9, 0, 0, 10, 10, TRUE))
  # Flag set, circular footprint, point inside circle → flag forces drop over geometry.
  expect_false(lasR:::.APITEST$cpp_writelas_buffer_decide(
    TRUE,  5, 5, 0, 0, 10, 10, TRUE))
})

# ----- AOI partition: passthrough cases (spec rev 5 tests 5, 6) -----

test_that("EPT partition: circle AOI passes through", {
  insp <- lasR:::.APITEST$cpp_ept_partition_inspect(
    ept, 16, list(),
    list(c(273500, 5274500, 50)))  # circle inside conf_bounds
  expect_equal(insp$nchunks, 1L)
  expect_equal(as.character(insp$shape_type), "circle")
})

test_that("EPT partition: rect AOI outside conf_bounds passes through", {
  insp <- lasR:::.APITEST$cpp_ept_partition_inspect(
    ept, 16, list(c(1, 2, 3, 4)))  # nowhere near the data
  expect_equal(insp$nchunks, 1L)
  expect_equal(as.character(insp$shape_type), "rect")
  # Note: get_chunk_with_query zeros the chunk bbox when no files overlap
  # the query — passthrough leaves the Shape* untouched, but the reported
  # chunk bbox reflects the no-file-match placeholder, not the original rect.
})

test_that("EPT partition: AOIs with nothing to partition skip the hierarchy walk", {
  # Only rectangles overlapping the data are partitioned. When there is none,
  # partition_ept() must not enumerate the whole hierarchy (tiles_built is
  # set only by an unfiltered walk); readers keep their own pruned walks.
  circles <- lasR:::.APITEST$cpp_ept_partition_inspect(
    ept, 16, list(), list(c(273500, 5274500, 50), c(273400, 5274400, 10)))
  expect_equal(circles$nchunks, 2L)
  expect_false(circles$tiles_built)

  disjoint <- lasR:::.APITEST$cpp_ept_partition_inspect(
    ept, 16, list(c(1, 2, 3, 4)), list(c(273500, 5274500, 50)))
  expect_equal(disjoint$nchunks, 2L)
  expect_false(disjoint$tiles_built)
})

test_that("EPT circle AOIs read the same under concurrent_files and sequential", {
  skip_if_not(has_omp_support())
  old <- get_parallel_strategy()
  on.exit(if (is.null(old)) unset_parallel_strategy() else set_parallel_strategy(old), add = TRUE)

  q <- reader_circles(c(273500, 5274400), c(5274500, 5274400), c(50, 10)) + summarise()
  set_parallel_strategy(sequential())
  ser <- exec(q, on = ept)
  set_parallel_strategy(concurrent_files(2))
  par <- exec(q, on = ept)
  expect_gt(ser$npoints, 0)
  expect_equal(par$npoints, ser$npoints)
  expect_equal(par$z_histogram, ser$z_histogram)
})

# ----- AOI partition: hierarchy walk failure (spec rev 5 test 9) -----

test_that("EPT partition: malformed sub-hierarchy with AOI → passthrough + warning", {
  src <- system.file("extdata", "ept-test-multi", package = "lasR")
  dst <- file.path(tempdir(), "ept-broken-subhier")
  unlink(dst, recursive = TRUE)
  dir.create(dst, showWarnings = FALSE)
  on.exit(unlink(dst, recursive = TRUE), add = TRUE)
  stopifnot(file.copy(file.path(src, "ept.json"), dst))
  dir.create(file.path(dst, "ept-data"), showWarnings = FALSE)
  dir.create(file.path(dst, "ept-hierarchy"), showWarnings = FALSE)
  stopifnot(all(file.copy(
    list.files(file.path(src, "ept-data"), full.names = TRUE),
    file.path(dst, "ept-data"))))
  stopifnot(all(file.copy(
    list.files(file.path(src, "ept-hierarchy"), full.names = TRUE),
    file.path(dst, "ept-hierarchy"))))

  # Engineer a -1 sub-page reference in the root hierarchy. The
  # fixture's root only contains leaves with positive counts, so we
  # add our own pointer to a sub-page that exists on disk but is
  # malformed. build_metadata returns on the first openable probe
  # (one of the existing leaves) and never visits this; ensure_tiles
  # walks the entire hierarchy and throws when it parses the malformed
  # sub-page.
  root_path <- file.path(dst, "ept-hierarchy", "0-0-0-0.json")
  root <- jsonlite::fromJSON(root_path)
  root[["2-0-0-0"]] <- -1L
  jsonlite::write_json(root, root_path, auto_unbox = TRUE)
  writeLines("{ not valid json",
             file.path(dst, "ept-hierarchy", "2-0-0-0.json"))

  endpoint <- file.path(dst, "ept.json")
  msg <- capture.output(
    insp <- lasR:::.APITEST$cpp_ept_partition_inspect(
      endpoint, 16, list(c(273400, 5274400, 273600, 5274600))),
    type = "message")
  expect_equal(insp$nchunks, 1L)
  expect_equal(as.character(insp$shape_type), "rect")
  expect_equal(insp$bbox[1, ], c(273400, 5274400, 273600, 5274600))
  expect_match(paste(msg, collapse = "\n"),
               "EPT hierarchy unavailable .* AOI partitioning skipped")
})

# ----- AOI partition: emission + owner bounds (spec rev 5 tests 2, 3, 4, 7, 8) -----

test_that("EPT partition: multi-tile rect AOI yields >1 strict-clipped sub-queries", {
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  insp <- lasR:::.APITEST$cpp_ept_partition_inspect(
    ept, 16, list(c(273360, 5274360, 273640, 5274640)))
  expect_gt(insp$nchunks, 1L)
  expect_true(all(insp$strict_clip))
  expect_true(all(as.character(insp$shape_type) == "rect"))
  cb <- insp$conf_bounds
  xmin_c <- max(273360, cb[1]); ymin_c <- max(5274360, cb[2])
  xmax_c <- min(273640, cb[3]); ymax_c <- min(5274640, cb[4])
  expect_true(all(insp$bbox[, 1] >= xmin_c - 1e-9))
  expect_true(all(insp$bbox[, 2] >= ymin_c - 1e-9))
  expect_true(all(insp$bbox[, 3] <= xmax_c + 1e-9))
  expect_true(all(insp$bbox[, 4] <= ymax_c + 1e-9))
  expect_true(all(abs(insp$owner_xmax - xmax_c) < 1e-9))
  expect_true(all(abs(insp$owner_ymax - ymax_c) < 1e-9))
})

test_that("EPT partition: tiny AOI inside one cell emits one sub-query", {
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  aoi <- c(273500, 5274500, 273505, 5274505)
  insp <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 16, list(aoi))
  expect_equal(insp$nchunks, 1L)
  expect_true(insp$strict_clip[1])
  expect_equal(insp$bbox[1, ], aoi, tolerance = 1e-9)
  expect_equal(insp$owner_xmax[1], aoi[3], tolerance = 1e-9)
  expect_equal(insp$owner_ymax[1], aoi[4], tolerance = 1e-9)
})

test_that("EPT partition: AOI extending past conf_bounds uses clamped owner_xmax", {
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  base <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 1)
  cb <- base$conf_bounds
  aoi <- c(cb[1] + 10, cb[2] + 10, cb[3] + 1000, cb[4] + 1000)
  insp <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 16, list(aoi))
  expect_gt(insp$nchunks, 0L)
  expect_true(all(insp$bbox[, 3] <= cb[3] + 1e-9))
  expect_true(all(insp$bbox[, 4] <= cb[4] + 1e-9))
  # CLAMPED owner_xmax (not the unclamped AOI max).
  expect_true(all(abs(insp$owner_xmax - cb[3]) < 1e-9))
  expect_true(all(abs(insp$owner_ymax - cb[4]) < 1e-9))
})

test_that("EPT partition: multiple disjoint AOIs each contribute sub-queries", {
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  # Each AOI straddles the cell midline at x=273500 so it splits into >=2
  # sub-queries; the two AOIs are disjoint in y. Total nchunks > length(aois)
  # exercises the "each AOI is independently partitioned" intent.
  aois <- list(
    c(273360, 5274360, 273510, 5274490),
    c(273490, 5274510, 273640, 5274640))
  insp <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 16, aois)
  expect_gt(insp$nchunks, length(aois))
  expect_true(all(insp$owner_xmax %in% c(aois[[1]][3], aois[[2]][3])))
})

test_that("EPT partition: mixed rect + circle splits the rect, passes circle through", {
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  insp <- lasR:::.APITEST$cpp_ept_partition_inspect(
    ept, 16,
    list(c(273360, 5274360, 273640, 5274640)),
    list(c(273500, 5274500, 30)))
  rects   <- as.character(insp$shape_type) == "rect"
  circles <- as.character(insp$shape_type) == "circle"
  expect_gt(sum(rects), 1L)
  expect_equal(sum(circles), 1L)
})

test_that("EPT partition: rect AOI parallel read equals serial AOI read exactly", {
  skip_if_not(has_omp_support())
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  q <- reader_rectangles(273360, 5274360, 273640, 5274640)
  par <- with_strategy(concurrent_files(4), exec(q + summarise(), on = ept))
  ser <- with_strategy(sequential(), exec(q + summarise(), on = ept))
  expect_equal(par$npoints,     ser$npoints)
  expect_equal(par$z_histogram, ser$z_histogram)
})

test_that("EPT auto-partition default target is 32 when LASR_EPT_PARTITIONS unset", {
  skip_if_not(has_omp_support())
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  aoi <- c(273360, 5274360, 273640, 5274640)
  q <- reader_rectangles(aoi[1], aoi[2], aoi[3], aoi[4]) + summarise()
  logf <- tempfile()
  on.exit(unlink(logf), add = TRUE)
  prev <- Sys.getenv("LASR_EPT_PARTITIONS", unset = NA)
  on.exit({
    if (is.na(prev)) Sys.unsetenv("LASR_EPT_PARTITIONS") else Sys.setenv(LASR_EPT_PARTITIONS = prev)
  }, add = TRUE)
  Sys.unsetenv("LASR_EPT_PARTITIONS")
  with_strategy(concurrent_files(16), exec(q, on = ept, verbose = TRUE, log_file = logf, progress = FALSE))
  chunks <- as.integer(sub(".*Chunks: ([0-9]+).*", "\\1",
                           grep("Chunks:", readLines(logf), value = TRUE)[1]))
  insp32 <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 32, list(aoi))
  expect_equal(chunks, insp32$nchunks)
})

test_that("EPT partition: depth iteration picks min d meeting target cell count", {
  # Unit-level test of the depth predicate. The local fixture's
  # max_tile_depth=1 caps both old (area ratio) and new (cell-count)
  # formulas to d=1, so an end-to-end test on it cannot discriminate.
  # cpp_ept_pick_depth bypasses the EPT loader so we can exercise
  # depths that real fixtures wouldn't reach.
  pick <- lasR:::.APITEST$cpp_ept_pick_depth

  # Square AOI fully covering the cube, target=4. cells_at(d=1) = 2*2 = 4.
  expect_equal(pick(0, 0, 285, 8, 4, list(c(0, 0, 285, 285))), 1L)

  # Square AOI fully covering the cube, target=16. cells_at(d=2) = 4*4 = 16.
  expect_equal(pick(0, 0, 285, 8, 16, list(c(0, 0, 285, 285))), 2L)

  # Long-thin AOI (280 × 5) with cap=8: the new formula correctly picks
  # d=4 because the x dim spans 16 cells at d=4 while y stays at 1.
  # Old formula picked d=5 (area ratio over-estimated). Validates the
  # primary motivating case for the change.
  expect_equal(pick(0, 0, 285, 8, 16, list(c(0, 0, 280, 5))), 4L)

  # Same AOI under a shallow cap (max_tile_depth=2): clamped to d=2
  # even though more cells would be needed to reach target=16.
  expect_equal(pick(0, 0, 285, 2, 16, list(c(0, 0, 280, 5))), 2L)

  # Two small disjoint AOIs that need d=2 to separate. At d=0 each AOI
  # covers 1 cell so the sum is 2 — still < target=8. At d=1 each AOI
  # still covers 1 cell (sum 2). At d=2 (cell=71.25m) each AOI covers
  # ceil(30/71.25)=1 in each dim so sum=2 — still < target. Loop falls
  # through to d=cap=3 where cells_at = ceil(30/35.6)=1 per side → 2
  # total. With target=8 unreachable, d ends at cap. Verifies the cap
  # behavior.
  expect_equal(pick(0, 0, 285, 3, 8, list(
    c(0,   0,   30,  30),
    c(120, 120, 150, 150)
  )), 3L)

  # Degenerate inputs: target=0 → d=0. max_tile_depth=0 → d=0.
  expect_equal(pick(0, 0, 285, 8, 0, list(c(0, 0, 100, 100))), 0L)
  expect_equal(pick(0, 0, 285, 0, 16, list(c(0, 0, 100, 100))), 0L)
})

test_that("EPT partition: long-thin rect AOI produces multi-cell partition", {
  # The previous depth formula used aoi_area/cube_area, which undercounted
  # long-thin AOIs: a strip ~280 m × 5 m has tiny area but spans the cube
  # in x. The cell-count iteration picks a depth where the AOI covers
  # multiple cells regardless of how degenerate one dimension is.
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  cb <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 1)$conf_bounds
  ymid <- (cb[2] + cb[4]) / 2
  thin <- c(cb[1] + 1, ymid - 2.5, cb[3] - 1, ymid + 2.5)
  insp <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 16, list(thin))
  expect_gt(insp$nchunks, 1L)
  expect_true(all(insp$strict_clip))
})

test_that("EPT partition: thin AOI parallel read equals serial AOI read exactly", {
  skip_if_not(has_omp_support())
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  q <- reader_rectangles(273360, 5274495, 273640, 5274505)  # thin strip
  par <- with_strategy(concurrent_files(4), exec(q + summarise(), on = ept))
  ser <- with_strategy(sequential(), exec(q + summarise(), on = ept))
  expect_equal(par$npoints,     ser$npoints)
  expect_equal(par$z_histogram, ser$z_histogram)
})

test_that("EPT partition: rect AOI parallel write equals serial AOI write exactly", {
  skip_if_not(has_omp_support())
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  out_par <- file.path(tempdir(), "ept-aoi-par")
  out_ser <- file.path(tempdir(), "ept-aoi-ser")
  dir.create(out_par, showWarnings = FALSE)
  dir.create(out_ser, showWarnings = FALSE)
  on.exit(unlink(c(out_par, out_ser), recursive = TRUE), add = TRUE)
  old <- get_parallel_strategy()
  on.exit(if (is.null(old)) unset_parallel_strategy() else set_parallel_strategy(old), add = TRUE)

  q <- reader_rectangles(273360, 5274360, 273640, 5274640)
  set_parallel_strategy(concurrent_files(4))
  exec(q + write_las(file.path(out_par, "*.las")), on = ept)
  set_parallel_strategy(sequential())
  exec(q + write_las(file.path(out_ser, "*.las")), on = ept)

  # A templated writer disables AOI partitioning, so both runs write one
  # file per AOI with the same name and the same points.
  expect_equal(list.files(out_par), list.files(out_ser))
  total <- function(d) sum(sapply(list.files(d, full.names = TRUE),
    function(f) exec(reader() + summarise(), on = f)$npoints))
  expect_equal(total(out_par), total(out_ser))
})

test_that("local EPT read leaves GDAL configuration options untouched", {
  old_env <- unset_ept_gdal_env()
  on.exit(restore_env(old_env), add = TRUE)

  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  tile <- file.path(dirname(ept), "ept-data", "1-0-0-0.laz")
  opts <- function(path = "") lasR:::.APITEST$cpp_gdal_options(ept_gdal_keys, path)

  expect_true(all(is.na(opts())))
  during <- lasR:::.APITEST$cpp_ept_gdal_options_while_open(ept, ept_gdal_keys, c("", tile))
  expect_true(all(is.na(during)))

  exec(reader() + summarise(), on = ept)
  expect_true(all(is.na(opts())))
  expect_true(all(is.na(opts(tile))))
})

# ----- write_las ownership on partition seams -----
#
# ept-test-seam holds four depth-1 tiles of a 100 m cube. partition_ept(4)
# splits it at x = 50 and y = 50, and seven points (Intensity 161 to 167) lie
# exactly on these seams. Intensity is a unique point id. With buffer 0, the
# reader flags a seam point BUFFERED in the lower/left chunk and CORE in the
# upper/right one, so write_las must write it once.

seam_ept <- system.file("extdata", "ept-test-seam", "ept.json", package = "lasR")
seam_ids <- 161:167

# Runs `pipeline` on seam_ept with the real Engine after partition_ept(4) has
# split the endpoint, whatever the auto-partition gate in execute.cpp decides
# (it keeps write_las away from partitioned chunks). Returns the chunk count.
exec_partitioned <- function(pipeline)
{
  json <- lasR:::.APIOPERATIONS$generate_json(pipeline, seam_ept, lasR:::parse_options(seam_ept, NULL))
  on.exit(unlink(json))
  lasR:::.APITEST$cpp_ept_exec_partitioned(json, 4L)
}

# Point ids (Intensity) stored in LAS files
point_ids <- function(files)
{
  ids <- lapply(files, function(f)
    exec(reader() + callback(function(data) data, expose = "i", no_las_update = TRUE), on = f)$Intensity)
  unlist(ids)
}

test_that("write_las writes a point on a partition seam once", {
  n <- jsonlite::fromJSON(seam_ept)$points
  d <- tempfile("ept-seam-")
  dir.create(d)
  on.exit(unlink(d, recursive = TRUE), add = TRUE)

  # One merged file
  out <- file.path(d, "merged.las")
  expect_equal(exec_partitioned(reader() + write_las(out)), 4L)
  ids <- point_ids(out)
  expect_length(ids, n)
  expect_setequal(ids, seq_len(n))

  # One file per chunk
  expect_equal(exec_partitioned(reader() + write_las(file.path(d, "*.las"))), 4L)
  files <- setdiff(list.files(d, pattern = "\\.las$", full.names = TRUE), out)
  expect_length(files, 4L)
  ids <- point_ids(files)
  expect_length(ids, n)
  expect_setequal(ids, seq_len(n))
})

test_that("write_las keep_buffer = TRUE still writes the buffered seam points", {
  n <- jsonlite::fromJSON(seam_ept)$points
  out <- tempfile("ept-seam-", fileext = ".las")
  on.exit(unlink(out), add = TRUE)

  exec_partitioned(reader() + write_las(out, keep_buffer = TRUE))
  ids <- point_ids(out)
  expect_setequal(ids, seq_len(n))
  expect_setequal(unique(ids[duplicated(ids)]), seam_ids)
})

test_that("templated write_las on an EPT with seam points has no duplicates under concurrent_files", {
  skip_if_not(has_omp_support())
  n <- jsonlite::fromJSON(seam_ept)$points
  d <- tempfile("ept-seam-")
  dir.create(d)
  on.exit(unlink(d, recursive = TRUE), add = TRUE)
  old <- get_parallel_strategy()
  on.exit(if (is.null(old)) unset_parallel_strategy() else set_parallel_strategy(old), add = TRUE)

  set_parallel_strategy(concurrent_files(4))
  exec(reader() + write_las(file.path(d, "*.las")), on = seam_ept)
  set_parallel_strategy(sequential())
  ids <- point_ids(list.files(d, full.names = TRUE))
  expect_length(ids, n)
  expect_setequal(ids, seq_len(n))
})

# ----- Tile fetches -----
#
# The tiles of a remote endpoint are fetched ahead of the reader by worker threads (see
# test-remote.R). A local endpoint has no fetch, so cpp_ept_failed_fetch() puts the outcome of
# one in the queue of a reader as a worker would have.

test_that("a tile fetch that threw is raised where the tile is read, never where the reader is destroyed", {
  out <- lasR:::.APITEST$cpp_ept_failed_fetch(ept)

  # The reader that needs the tile hears about it, once
  expect_equal(out$caught, "fetch failed on purpose")

  # and finds its queue in order: it reads on, every point of the endpoint
  expect_equal(out$npoints, jsonlite::fromJSON(ept)$points)

  # A reader destroyed with fetches it gave up, one that threw and one that staged a tile in
  # /vsimem/, does not throw (the process would have terminated) and frees the tile
  expect_true(out$unlinked)
  expect_length(lasR:::.APITEST$cpp_ept_staged_tiles(), 0L)
})

test_that("a local EPT endpoint is read without a fetch thread", {
  out <- lasR:::.APITEST$cpp_ept_read(ept, -1)
  expect_equal(out$npoints, jsonlite::fromJSON(ept)$points)
  expect_equal(out$threads, 0L)
  expect_length(lasR:::.APITEST$cpp_ept_staged_tiles(), 0L)
})

test_that("a local EPT tile that cannot be opened is skipped with a warning", {
  d <- tempfile("ept-missing-")
  dir.create(d)
  on.exit(unlink(d, recursive = TRUE), add = TRUE)
  file.copy(list.files(dirname(ept), full.names = TRUE), d, recursive = TRUE)
  # Not the first tile: the reader opens that one to learn the schema
  unlink(file.path(d, "ept-data", "1-1-1-0.laz"))
  broken <- file.path(d, "ept.json")

  full <- exec(reader() + summarise(), on = ept)
  msg <- capture.output(ans <- exec(reader() + summarise(), on = broken), type = "message")

  expect_match(paste(msg, collapse = "\n"), "Failed to open EPT tile .*1-1-1-0\\.laz")
  expect_gt(ans$npoints, 0)
  expect_lt(ans$npoints, full$npoints)
})

# ----- What a run returns does not depend on the endpoint being partitioned -----
#
# execute.cpp cuts an endpoint into cells only for a pipeline whose stages cannot tell the cells from
# the chunks the user asked for (Stage::is_chunk_agnostic). ept-test-multi is cut in four cells, at
# x = 273500 and y = 5274500, and each read below reaches across them.

ept_reads <- list(
  whole     = function() reader(),
  rectangle = function() reader_rectangles(273360, 5274360, 273640, 5274640),
  # Two rectangles across the cells, one inside a cell
  rectangles = function() reader_rectangles(c(273360, 273420, 273520), c(5274360, 5274420, 5274520),
                                            c(273560, 273640, 273640), c(5274560, 5274640, 5274640)),
  # An L that misses the upper right cell
  polygon   = function() reader(aoi = "POLYGON((273360 5274360, 273640 5274360, 273640 5274480, 273480 5274480, 273480 5274640, 273360 5274640, 273360 5274360))"))

# Number of chunks of a run, from its log
ept_chunks <- function(pipeline, strategy, ...)
{
  log <- tempfile()
  on.exit(unlink(log))
  with_strategy(strategy, exec(pipeline, on = ept, log_file = log, ...))
  as.integer(sub("^ *Chunks: ", "", grep("^ *Chunks: [0-9]+$", readLines(log), value = TRUE)))
}

# Whether the engine may cut the chunks of a pipeline on its own
chunk_agnostic <- function(pipeline, ...)
{
  json <- lasR:::.APIOPERATIONS$generate_json(pipeline, ept, lasR:::parse_options(ept, NULL, ...))
  on.exit(unlink(json))
  lasR:::.APITEST$cpp_pipeline_chunk_agnostic(json)
}

# Runs the pipeline `make()` builds, sequentially and under concurrent_files(4)
both_ways <- function(make, ...)
{
  list(ser = with_strategy(sequential(), exec(make(), on = ept, ...)),
       par = with_strategy(concurrent_files(4), exec(make(), on = ept, ...)))
}

# The values of a raster file, without the name of the file
raster_values <- function(file) as.vector(terra::values(terra::rast(file)))

# Runs a pipeline on the cells of the endpoint whatever the gate says, one cell after the other,
# from the first to the last or from the last to the first. Under concurrent_files() the cells
# complete in any order, and where two of them write the same pixel the one written last stays:
# a raster that is the same both ways does not depend on that order
on_cells <- function(pipeline, reverse = FALSE, ...)
{
  json <- lasR:::.APIOPERATIONS$generate_json(pipeline, ept, lasR:::parse_options(ept, NULL, ...))
  on.exit(unlink(json))
  lasR:::.APITEST$cpp_ept_exec_partitioned(json, 4L, reverse)
}

# What summarise() returns, without what depends on nothing but the run (the CRS object)
summary_fields <- c("npoints", "nsingle", "nwithheld", "nsynthetic", "npoints_per_return", "npoints_per_class", "z_histogram", "i_histogram", "epsg", "area", "density", "pulse_density")

test_that("summarise(metrics) returns one row per chunk the user asked for under concurrent_files", {
  skip_if_not(has_omp_support())

  for (read in ept_reads)
  {
    make <- function() read() + summarise(metrics = c("z_mean", "z_max", "count"))
    expect_false(chunk_agnostic(make()))

    ans <- both_ways(make)
    expect_equal(ans$par$metrics, ans$ser$metrics)
    expect_equal(sum(ans$par$metrics$count), ans$par$npoints)
    expect_equal(ept_chunks(make(), concurrent_files(4)), nrow(ans$ser$metrics))
  }
})

test_that("hulls() returns one polygon per chunk the user asked for under concurrent_files", {
  skip_if_not(has_omp_support())

  # The chunks of several queries are written in the order they complete
  areas <- function(x) sort(as.numeric(sf::st_area(x)))

  for (read in ept_reads)
  {
    make <- function() read() + hulls()
    expect_false(chunk_agnostic(make()))

    ans <- both_ways(make)
    expect_equal(nrow(ans$par), nrow(ans$ser))
    expect_equal(areas(ans$par), areas(ans$ser))
  }

  # The contour of a triangulation, and the triangulation itself, are one feature per chunk too
  make <- function() { mesh <- triangulate(filter = keep_ground(), ofile = tempgpkg()); reader() + mesh + hulls(mesh) }
  ans <- both_ways(make)
  expect_equal(nrow(ans$par$hulls), 1L)
  expect_equal(nrow(ans$par$triangulate), nrow(ans$ser$triangulate))
  expect_equal(areas(ans$par$hulls), areas(ans$ser$hulls))
})

test_that("callback() returns one value per chunk the user asked for under concurrent_files", {
  skip_if_not(has_omp_support())

  for (read in ept_reads)
  {
    make <- function() read() + callback(function(data) nrow(data), expose = "xyz")
    expect_false(chunk_agnostic(make()))

    # A pipeline that calls R is not run with concurrent files and says so
    capture.output(ans <- both_ways(make), type = "message")
    expect_equal(ans$par, ans$ser)
  }
})

test_that("stages that write one file per chunk write the files of a sequential run under concurrent_files", {
  skip_if_not(has_omp_support())

  # Runs `stage(dir)` after `read` under `strategy` and returns the names of the files it wrote
  files <- function(read, stage, strategy)
  {
    d <- tempfile("ept-template-")
    dir.create(d)
    on.exit(unlink(d, recursive = TRUE))
    with_strategy(strategy, exec(read() + stage(d), on = ept))
    sort(list.files(d))
  }

  stages <- list(
    write_las     = function(d) write_las(file.path(d, "*.las")),
    write_pcd     = function(d) write_pcd(file.path(d, "*.pcd")),
    rasterize     = function(d) rasterize(5, "z_p95", ofile = file.path(d, "*.tif")),
    local_maximum = function(d) local_maximum(5, ofile = file.path(d, "*.gpkg")),
    multichm      = function(d) multichm(ofile = file.path(d, "*.gpkg")))

  for (name in names(stages))
  {
    stage <- stages[[name]]
    expect_false(chunk_agnostic(reader() + stage(tempdir())), label = paste(name, "to templated files is chunk agnostic"))

    for (read in ept_reads[c("whole", "rectangle", "rectangles")])
    {
      ser <- files(read, stage, sequential())
      par <- files(read, stage, concurrent_files(4))
      expect_gt(length(ser), 0L)
      expect_equal(par, ser, label = paste("files of", name))
    }
  }
})

test_that("an endpoint written to one COPC or LAZ file is the same file under concurrent_files", {
  skip_if_not(has_omp_support())

  # A writer of one file for all the chunks is not chunk agnostic and cannot run with concurrent
  # files: the endpoint is not partitioned and the run says it is not parallelised. The file is
  # finished once, after the last chunk
  stages <- list(copc = function(o) write_copc(o, experimental_writer = TRUE, max_depth = 3),
                 laz  = function(o) write_las(o))
  npoints <- function(file) exec(reader() + summarise(), on = file)$npoints

  for (read in ept_reads[c("whole", "rectangles")])
  {
    written <- list()
    for (name in names(stages))
    {
      ext <- if (name == "copc") ".copc.laz" else ".laz"
      o <- c(ser = tempfile(fileext = ext), par = tempfile(fileext = ext))
      on.exit(unlink(o), add = TRUE)
      expect_false(chunk_agnostic(read() + stages[[name]](o[["ser"]])))
      with_strategy(sequential(), exec(read() + stages[[name]](o[["ser"]]), on = ept))
      capture.output(with_strategy(concurrent_files(4), exec(read() + stages[[name]](o[["par"]]), on = ept)), type = "message")
      expect_equal(unname(tools::md5sum(o[["par"]])), unname(tools::md5sum(o[["ser"]])), label = paste("file of", name))
      written[[name]] <- o[["ser"]]
    }
    expect_equal(npoints(written$copc), npoints(written$laz))
  }
})

test_that("local_maximum() and multichm() return the tree tops of a sequential run under concurrent_files", {
  skip_if_not(has_omp_support())

  tops <- function(x) { xyz <- sf::st_coordinates(x); xyz[order(xyz[, 1], xyz[, 2], xyz[, 3]), , drop = FALSE] }

  for (make in list(function() reader() + local_maximum(5), function() reader() + multichm()))
  {
    expect_false(chunk_agnostic(make()))
    ans <- both_ways(make)
    expect_gt(nrow(ans$ser), 0L)
    expect_equal(tops(ans$par), tops(ans$ser))
  }
})

test_that("stop_if stages decide on the chunks the user asked for under concurrent_files", {
  skip_if_not(has_omp_support())

  make <- function() stop_if_outside(273360, 5274360, 273490, 5274490) + reader() + rasterize(2, "z_p95")
  expect_false(chunk_agnostic(make()))
  expect_equal(ept_chunks(make(), concurrent_files(4)), 1L)
})

test_that("an independent EPT endpoint stays one job under concurrent_files", {
  skip_if_not(has_omp_support())

  # independent_files never splits a file or an endpoint, whatever the pipeline
  make <- function() reader() + summarise()
  expect_equal(ept_chunks(make(), concurrent_files(4)), 4L)
  expect_equal(ept_chunks(make(), concurrent_files(4), independent_files = TRUE), 1L)

  ans <- both_ways(make, independent_files = TRUE)
  expect_equal(ans$par$npoints, ans$ser$npoints)
})

test_that("an endpoint is not partitioned for a stage that a chunk edge would change", {
  skip_if_not(has_omp_support())

  # Each of these returned something else on the four cells of the endpoint than on the endpoint:
  # a triangulation or a cloth stops at the edge of the chunk whatever the buffer, a statistic of
  # the chunk is one of the cell, a window reaches further than the buffer of its stage.
  dtm <- function(f) { mesh <- triangulate(filter = keep_ground()); reader() + mesh + rasterize(2, mesh, ofile = f) }
  rasters <- list(
    dtm      = dtm,
    windowed = function(f) reader() + rasterize(c(1, 3), "max", ofile = f),
    pit_fill = function(f) { chm <- rasterize(1, "max"); reader() + chm + pit_fill(chm, ofile = f) },
    spikefree = function(f) reader() + spikefree(1, ofile = f))

  for (name in names(rasters))
  {
    make <- rasters[[name]]
    f <- c(tempfile(fileext = ".tif"), tempfile(fileext = ".tif"))
    expect_false(chunk_agnostic(make(f[1])), label = paste(name, "is chunk agnostic"))
    with_strategy(sequential(), exec(make(f[1]), on = ept))
    with_strategy(concurrent_files(4), exec(make(f[2]), on = ept))
    expect_equal(raster_values(f[2]), raster_values(f[1]), label = paste("raster of", name))
    unlink(f)
  }

  classes <- list(
    sor      = function() reader() + classify_with_sor() + summarise(),
    voxel    = function() reader() + sampling_voxel(2) + summarise())

  for (name in names(classes))
  {
    make <- classes[[name]]
    expect_false(chunk_agnostic(make()), label = paste(name, "is chunk agnostic"))
    ans <- both_ways(make)
    expect_equal(ans$par$npoints_per_class, ans$ser$npoints_per_class, label = paste("classes of", name))
  }

  # The ground classifications do not return the same from one run to the next, or from one
  # number of threads to another, so there is nothing to compare: they are not agnostic either
  expect_false(chunk_agnostic(reader() + classify_with_csf() + summarise()))
  expect_false(chunk_agnostic(reader() + classify_with_ptd() + summarise()))

  # Not checked yet, so not partitioned
  expect_false(chunk_agnostic(reader() + geometry_features(10, features = "p") + summarise()))
  expect_false(chunk_agnostic(reader() + classify_with_ivf() + summarise()))
  expect_false(chunk_agnostic(reader() + transform_crs(32617) + summarise()))
})

test_that("a streamed raster is not cut where a pixel would get the points of one side only", {
  skip_if_not(has_omp_support())

  # The cells of the endpoint are not aligned on the pixels. Without a buffer the pixels astride
  # two cells were written twice, each time from the points of one cell
  for (op in c("max", "count"))
  {
    make <- function(f) reader() + rasterize(1, op, ofile = f)
    f <- c(tempfile(fileext = ".tif"), tempfile(fileext = ".tif"), tempfile(fileext = ".tif"), tempfile(fileext = ".tif"))

    expect_false(chunk_agnostic(make(f[1])))
    with_strategy(sequential(), exec(make(f[1]), on = ept))
    with_strategy(concurrent_files(4), exec(make(f[2]), on = ept))
    expect_equal(raster_values(f[2]), raster_values(f[1]))

    # With the buffer of a pixel the run asks for, both sides of a seam are read: the endpoint is cut
    expect_true(chunk_agnostic(make(f[3]), buffer = 1))
    expect_equal(ept_chunks(make(f[3]), concurrent_files(4), buffer = 1), 4L)
    with_strategy(sequential(), exec(make(f[4]), on = ept, buffer = 1))
    expect_equal(raster_values(f[3]), raster_values(f[4]))
    unlink(f)
  }
})

test_that("a partitioned endpoint returns what the endpoint read in one chunk returns", {
  skip_if_not(has_omp_support())

  same_summary <- function(par, ser)
  {
    # The area is the one of the chunks the user asked for, not of the cells that were read: the
    # cell of the polygon's bounding box that misses the polygon is never read
    for (field in summary_fields)
      expect_equal(par[[field]], ser[[field]], label = field)
  }

  # Counts, for every kind of read. The log tells the endpoint was cut indeed
  cells <- c(whole = 4L, rectangle = 4L, rectangles = 9L, polygon = 3L)
  for (name in names(ept_reads))
  {
    make <- function() ept_reads[[name]]() + summarise()
    expect_true(chunk_agnostic(make()))
    expect_equal(ept_chunks(make(), concurrent_files(4)), cells[[name]], label = paste("chunks of", name))
    expect_equal(ept_chunks(make(), sequential()), if (name == "rectangles") 3L else 1L)

    ans <- both_ways(make)
    same_summary(ans$par, ans$ser)
  }

  # Stages that work point by point or within the buffer they ask for
  make <- function()
  {
    reader() + delete_points(keep_z_above(795)) + edit_attribute(keep_z_above(815), "UserData", 3L) +
      add_extrabytes("int", "extra", "an attribute") + remove_attribute("PointSourceID") + set_crs(2949) +
      classify_with_ipf(1, 2L) + summarise()
  }
  expect_true(chunk_agnostic(make()))
  expect_equal(ept_chunks(make(), concurrent_files(4)), 4L)
  ans <- both_ways(make)
  same_summary(ans$par, ans$ser)

  # Rasters, pixel by pixel. A focal reads the raster of another stage: the run needs the buffer of
  # both, which it has not on its own
  rasters <- list(
    list(make = function(f) reader() + rasterize(2, c("z_p95", "count", "i_mean"), ofile = f), buffer = 0),
    list(make = function(f) { chm <- rasterize(1, "max"); reader() + chm + focal(chm, 3, fun = "mean", ofile = f) }, buffer = 4),
    list(make = function(f) ept_reads$rectangles() + rasterize(2, "z_p95", ofile = f), buffer = 0),
    list(make = function(f) ept_reads$polygon() + rasterize(2, "z_p95", ofile = f), buffer = 0))

  for (raster in rasters)
  {
    make <- raster$make
    f <- c(tempfile(fileext = ".tif"), tempfile(fileext = ".tif"))
    expect_true(chunk_agnostic(make(f[1]), buffer = raster$buffer))
    expect_gt(ept_chunks(make(f[1]), concurrent_files(4), buffer = raster$buffer), ept_chunks(make(f[2]), sequential(), buffer = raster$buffer))
    expect_identical(raster_values(f[1]), raster_values(f[2]))
    unlink(f)
  }
})

test_that("the buffers of chained stages add up before an endpoint is cut", {
  skip_if_not(has_omp_support())

  f <- replicate(6, tempfile(fileext = ".tif"))
  on.exit(unlink(f))

  # A cell writes the pixels it touches, up to one pixel beyond its edge. With a noise filter of
  # 1 m before, the points of these pixels need their neighbours 1 m further: 2 m in all, where
  # the run has the largest buffer of the two, 1 m. The points on the outer edge of what a cell
  # read were deleted for want of neighbours, and the pixels along the seams depended on the cell
  # written last: 6 to 21 of them differed from one run to the next
  noise <- function(f) reader() + classify_with_ipf(1, 0L) + delete_noise() + rasterize(1, "max", ofile = f)

  expect_false(chunk_agnostic(noise(f[1])))
  expect_false(chunk_agnostic(noise(f[1]), buffer = 1))
  expect_false(chunk_agnostic(noise(f[1]), buffer = 1.5))
  expect_equal(ept_chunks(noise(f[1]), concurrent_files(4)), 1L)
  with_strategy(concurrent_files(1), exec(noise(f[2]), on = ept))
  expect_identical(raster_values(f[1]), raster_values(f[2]))

  # This is what the cells would write with that buffer, the last one first
  on_cells(noise(f[3]), reverse = TRUE)
  expect_false(identical(raster_values(f[3]), raster_values(f[2])))

  # With the buffer of the chain the endpoint is cut, and the order of the cells does not matter
  expect_true(chunk_agnostic(noise(f[1]), buffer = 2))
  expect_equal(ept_chunks(noise(f[1]), concurrent_files(4), buffer = 2), 4L)
  with_strategy(concurrent_files(1), exec(noise(f[2]), on = ept, buffer = 2))
  on_cells(noise(f[3]), reverse = FALSE, buffer = 2)
  on_cells(noise(f[4]), reverse = TRUE, buffer = 2)
  for (i in c(1, 3, 4)) expect_identical(raster_values(f[i]), raster_values(f[2]))

  # Two noise filters and a raster: 1 + 2 + 2
  twice <- function(f) reader() + classify_with_ipf(1, 2L) + classify_with_ipf(2, 5L) + delete_noise() + rasterize(2, "z_mean", ofile = f)
  expect_false(chunk_agnostic(twice(f[1]), buffer = 4.5))
  expect_true(chunk_agnostic(twice(f[1]), buffer = 5))

  # A focal reads the raster of another stage as far as its window: 3 + 3 + 1 for two of them
  smooth <- function(f) { chm <- rasterize(1, "max"); sm <- focal(chm, 3, fun = "mean"); reader() + chm + sm + focal(sm, 3, fun = "max", ofile = f) }
  expect_false(chunk_agnostic(smooth(f[1])))
  expect_false(chunk_agnostic(smooth(f[1]), buffer = 6.5))
  expect_true(chunk_agnostic(smooth(f[1]), buffer = 7))
  expect_equal(ept_chunks(smooth(f[5]), concurrent_files(4), buffer = 7), 4L)
  with_strategy(concurrent_files(1), exec(smooth(f[6]), on = ept, buffer = 7))
  expect_identical(raster_values(f[5]), raster_values(f[6]))

  # Stages that only read the points do not add up: the largest buffer serves them all. Here the
  # run has the 4 m of the first raster, the second one is streamed and asks for none
  expect_true(chunk_agnostic(reader() + rasterize(4, "z_p95") + rasterize(2, "count", ofile = f[1])))
  expect_false(chunk_agnostic(reader() + rasterize(4, "z_p95") + rasterize(8, "max", ofile = f[1])))
  expect_true(chunk_agnostic(reader() + rasterize(4, "z_p95") + rasterize(8, "max", ofile = f[1]), buffer = 8))
})

test_that("a stage whose grid depends on the extent of the chunk keeps the chunks of the user", {
  skip_if_not(has_omp_support())

  f <- replicate(2, tempfile(fileext = ".tif"))
  on.exit(unlink(f))

  # filter_with_grid(), keep_latest() and sort_points() build their grid on the points of the
  # chunk: a point on its lowest line joins the cell above, so the cell of a point depends on
  # where the chunk ends. No buffer makes up for that
  stages <- list(
    filter_with_grid = function() filter_with_grid(3, "max"),
    keep_latest      = function() keep_latest(3),
    sort_points      = function() sort_points())

  for (name in names(stages))
  {
    make <- function(f) reader() + stages[[name]]() + rasterize(2, "count", ofile = f) + summarise()
    expect_false(chunk_agnostic(make(f[1])), label = paste(name, "is chunk agnostic"))
    expect_false(chunk_agnostic(make(f[1]), buffer = 20), label = paste(name, "is chunk agnostic with a buffer"))

    # keep_latest() warns about week time
    capture.output(type = "message",
    {
      expect_equal(ept_chunks(make(f[1]), concurrent_files(4)), 1L, label = paste("chunks of", name))
      ser <- with_strategy(concurrent_files(1), exec(make(f[2]), on = ept))
      par <- with_strategy(concurrent_files(4), exec(make(f[1]), on = ept))
    })
    expect_identical(raster_values(f[1]), raster_values(f[2]), label = paste("raster after", name))
    for (field in summary_fields) expect_equal(par$summary[[field]], ser$summary[[field]], label = paste(field, "after", name))
  }
})

test_that("a raster is cut only at a resolution whose pixels do not depend on the chunk", {
  skip_if_not(has_omp_support())

  f <- replicate(4, tempfile(fileext = ".tif"))
  on.exit(unlink(f))

  # Each chunk has a grid of its own, started on a multiple of the resolution. At 0.3 m these
  # multiples are not exact numbers: the pixel of a point, and the place of a chunk in the raster
  # it is written to, depend on the chunk
  coarse <- function(f) reader() + rasterize(0.3, "count", ofile = f)
  expect_false(chunk_agnostic(coarse(f[1])))
  expect_false(chunk_agnostic(coarse(f[1]), buffer = 0.6))
  expect_equal(ept_chunks(coarse(f[1]), concurrent_files(4), buffer = 0.6), 1L)
  with_strategy(concurrent_files(1), exec(coarse(f[2]), on = ept, buffer = 0.6))
  expect_identical(raster_values(f[1]), raster_values(f[2]))
  expect_false(chunk_agnostic(reader() + rasterize(0.1, c("count", "z_mean"), ofile = f[1])))

  # A multiple of 1/1024 is exact
  fine <- function(f) reader() + rasterize(0.25, c("count", "z_mean"), ofile = f)
  expect_true(chunk_agnostic(fine(f[1])))
  expect_equal(ept_chunks(fine(f[1]), concurrent_files(4)), 4L)
  with_strategy(concurrent_files(1), exec(fine(f[2]), on = ept))
  on_cells(fine(f[3]), reverse = FALSE)
  on_cells(fine(f[4]), reverse = TRUE)
  for (i in c(1, 3, 4)) expect_identical(raster_values(f[i]), raster_values(f[2]))
  expect_true(chunk_agnostic(reader() + rasterize(1.5, "z_p95", ofile = f[1])))
  expect_true(chunk_agnostic(reader() + rasterize(20, "z_p95", ofile = f[1])))
})

test_that("chains of chunk agnostic stages return the same on the cells and on the endpoint", {
  skip_if_not(has_omp_support())

  # Stages declared chunk agnostic, with the buffer each asks for. An edit changes the points the
  # stages after it read. A product only reads them: `held` is the buffer the run has for it on
  # its own, none for a streamed raster
  edits <- list(
    noise  = list(stage = function() classify_with_ipf(1, 0L) + delete_noise(), buffer = 1),
    sparse = list(stage = function() classify_with_ipf(1.5, 2L) + edit_attribute(keep_noise(), "UserData", 9L) + delete_noise(), buffer = 1.5),
    points = list(stage = function() delete_points(keep_z_above(815)) + edit_attribute(keep_z_above(800), "UserData", 3L) + add_extrabytes("int", "extra", "an attribute") + remove_attribute("PointSourceID"), buffer = 0))

  products <- list(
    chm     = list(stage = function(f) rasterize(1, "max", ofile = f), buffer = 1, held = 0),
    metrics = list(stage = function(f) rasterize(2, c("count", "z_mean", "i_mean", "z_p95"), ofile = f), buffer = 2, held = 2),
    smooth  = list(stage = function(f) { chm <- rasterize(0.5, c("max", "count")); chm + focal(chm, 2, fun = "mean", ofile = f) }, buffer = 2.5, held = 2),
    two     = list(stage = function(f) rasterize(4, "z_mean") + rasterize(1, c("min", "count"), ofile = f), buffer = 4, held = 4))

  reads <- ept_reads[c("whole", "rectangle", "polygon")]
  cells <- c(whole = 4L, rectangle = 4L, polygon = 3L)

  # Every chain of none, one or two edits, in both orders, each with a product and a read in turn
  orders <- c(list(character(0)), as.list(names(edits)))
  for (a in names(edits)) for (b in setdiff(names(edits), a)) orders <- c(orders, list(c(a, b)))

  cut <- 0L
  for (i in seq_along(orders))
  {
    chain   <- orders[[i]]
    product <- products[[(i - 1) %% length(products) + 1]]
    read    <- names(reads)[(i - 1) %% length(reads) + 1]
    label   <- paste(c(read, chain, names(products)[(i - 1) %% length(products) + 1]), collapse = " + ")

    make <- function(f)
    {
      pipeline <- reads[[read]]()
      for (name in chain) pipeline <- pipeline + edits[[name]]$stage()
      pipeline + product$stage(f) + summarise()
    }

    # The buffers of the edits add to the one of the product that reads what they leave. The run
    # has the largest buffer of its stages: it is cut on its own only when that covers the chain
    reach <- vapply(chain, function(name) edits[[name]]$buffer, 0)
    need  <- sum(reach) + product$buffer
    held  <- max(c(0, reach, product$held))

    f <- replicate(4, tempfile(fileext = ".tif"))
    expect_equal(chunk_agnostic(make(f[1])), need <= held, label = paste(label, "is cut without a buffer"))
    if (need > held) expect_false(chunk_agnostic(make(f[1]), buffer = need - 0.25), label = paste(label, "is cut with too short a buffer"))
    expect_true(chunk_agnostic(make(f[1]), buffer = need), label = paste(label, "is cut with the buffer of the chain"))

    log <- tempfile()
    ser <- with_strategy(concurrent_files(1), exec(make(f[1]), on = ept, buffer = need))
    par <- with_strategy(concurrent_files(4), exec(make(f[2]), on = ept, buffer = need, log_file = log))
    on_cells(make(f[3]), reverse = FALSE, buffer = need)
    on_cells(make(f[4]), reverse = TRUE, buffer = need)

    # The endpoint was cut indeed
    chunks <- as.integer(sub("^ *Chunks: ", "", grep("^ *Chunks: [0-9]+$", readLines(log), value = TRUE)))
    expect_equal(chunks, cells[[read]], label = paste("chunks of", label))
    cut <- cut + (chunks > 1L)

    expect_identical(raster_values(f[2]), raster_values(f[1]), label = paste("raster of", label, "under concurrent_files(4)"))
    expect_identical(raster_values(f[3]), raster_values(f[1]), label = paste("raster of", label, "on the cells"))
    expect_identical(raster_values(f[4]), raster_values(f[1]), label = paste("raster of", label, "on the cells, the last one first"))
    for (field in summary_fields) expect_equal(par$summary[[field]], ser$summary[[field]], label = paste(field, "of", label))
    unlink(c(f, log))
  }

  expect_equal(cut, length(orders))
})

test_that("memory-sized chunks keep a query outside a partitioned endpoint", {
  # Two rectangles: one across the four cells of the endpoint, one beyond the data (they end at
  # x = 273643) whose buffer alone reaches them
  inside  <- c(273400, 5274400, 273600, 5274600)
  outside <- c(273646, 5274490, 273652, 5274510)

  # partition_ept() cuts the first into four cells and passes the second through
  msg <- capture.output(type = "message",
    cells <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 4, list(inside, outside), buffer = 10))
  expect_match(paste(msg, collapse = "\n"), "cannot find any file in [273646.0, 5274490.0, 273652.0, 5274510.0]", fixed = TRUE)
  expect_equal(cells$nchunks, 5L)
  expect_equal(cells$strict_clip, c(TRUE, TRUE, TRUE, TRUE, FALSE))
  expect_equal(cells$empty, c(FALSE, FALSE, FALSE, FALSE, TRUE))
  expect_equal(cells$part_of, c(0L, 0L, 0L, 0L, -1L))

  # A budget of 300 kB at 100 bytes per point tiles each cell: the tiles replace the queries, and
  # the query outside must still be among them for get_chunk_with_query() to report it. It is
  # nobody's part and was not made strict; the tiles keep what their cell had
  msg <- capture.output(type = "message",
    tiles <- lasR:::.APITEST$cpp_ept_partition_inspect(ept, 4, list(inside, outside), buffer = 10, budget_bytes = 3e5, bytes_per_point = 100))
  expect_match(paste(msg, collapse = "\n"), "cannot find any file in [273646.0, 5274490.0, 273652.0, 5274510.0]", fixed = TRUE)
  n <- tiles$nchunks
  expect_gt(n, 8L)
  expect_equal(sum(tiles$empty), 1L)
  expect_true(tiles$empty[n])
  expect_false(tiles$strict_clip[n])
  expect_equal(tiles$part_of[n], -1L)
  expect_true(all(tiles$strict_clip[-n]))
  expect_equal(tiles$part_of[-n], rep(0L, n - 1L))
  expect_equal(tiles$part_of_area[-n], rep(200 * 200, n - 1L))
  expect_equal(unique(tiles$owner_xmax[-n]), 273600)
  expect_equal(unique(tiles$owner_ymax[-n]), 5274600)

  # The tiles cover the rectangle inside once
  bb <- tiles$bbox[-n, , drop = FALSE]
  expect_equal(sum((bb[, 3] - bb[, 1]) * (bb[, 4] - bb[, 2])), 200 * 200)
})
