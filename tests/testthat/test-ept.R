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
