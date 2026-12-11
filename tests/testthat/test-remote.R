test_that("remote COPC reads correctly via HTTP",
{
  skip_if_not_installed("httpuv")

  f <- system.file("extdata", "example.copc.laz", package = "lasR")
  data_dir <- dirname(f)

  # Start a local HTTP server
  port   <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = data_dir)))
  on.exit(httpuv::stopServer(server), add = TRUE)

  url <- paste0("http://127.0.0.1:", port, "/example.copc.laz")

  # Read remote
  pipeline_remote <- reader() + summarise()
  ans_remote <- exec(pipeline_remote, on = url)

  # Read local
  pipeline_local <- reader() + summarise()
  ans_local <- exec(pipeline_local, on = f)

  expect_equal(ans_remote$npoints, ans_local$npoints)
})

test_that("remote COPC with copc_depth works",
{
  skip_if_not_installed("httpuv")

  f <- system.file("extdata", "example.copc.laz", package = "lasR")
  data_dir <- dirname(f)

  port   <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = data_dir)))
  on.exit(httpuv::stopServer(server), add = TRUE)

  url <- paste0("http://127.0.0.1:", port, "/example.copc.laz")

  pipeline_remote <- reader(depth = 0) + summarise()
  ans_remote <- exec(pipeline_remote, on = url)

  pipeline_local <- reader(depth = 0) + summarise()
  ans_local <- exec(pipeline_local, on = f)

  expect_equal(ans_remote$npoints, ans_local$npoints)
})

test_that("remote non-COPC file reads correctly",
{
  skip_if_not_installed("httpuv")

  f <- system.file("extdata", "Example.laz", package = "lasR")
  data_dir <- dirname(f)

  port <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = data_dir)))
  on.exit(httpuv::stopServer(server), add = TRUE)

  url <- paste0("http://127.0.0.1:", port, "/Example.laz")

  pipeline_remote <- reader() + summarise()
  ans_remote <- exec(pipeline_remote, on = url)

  pipeline_local <- reader() + summarise()
  ans_local <- exec(pipeline_local, on = f)

  expect_equal(ans_remote$npoints, ans_local$npoints)
})

test_that("remote file with invalid URL fails gracefully",
{
  expect_error(exec(reader() + summarise(), on = "https://localhost:65535/nonexistent.copc.laz"))
})

test_that("public remote COPC endpoint works",
{
  skip_if_not(nzchar(Sys.which("curl")) || capabilities("libcurl"), "No network available")

  url <- "https://s3.amazonaws.com/hobu-lidar/autzen-classified.copc.laz"

  pipeline <- reader(depth = 0) + summarise()
  ans <- exec(pipeline, on = url)

  expect_true(ans$npoints > 0)
  expect_true(ans$npoints < 100000)

  pipeline <- reader(depth = 1) + summarise()
  ans <- exec(pipeline, on = url)

  expect_true(ans$npoints > 100000)
  expect_true(ans$npoints < 140000)
})

test_that("Spatial query from remote copc file",
{
  url <- "https://s3.amazonaws.com/hobu-lidar/autzen-classified.copc.laz"

  pipeline <-  reader_circles(637368.8, 851944.8, 15) + summarise()
  ans <- exec(pipeline, on = url)

  expect_equal(ans$npoints, 831)
})


test_that("Build a VPC file from remote file",
{
  url <- "https://s3.amazonaws.com/hobu-lidar/autzen-classified.copc.laz"

  o = tempfile(fileext = ".vpc")
  pipeline <- write_vpc(o)
  ans <- exec(pipeline, on = url)

  ans = sf::st_read(ans, quiet = TRUE, stringsAsFactors = TRUE)

  expect_true(file.exists(o))
  expect_equal(ans$pc.count, 10653336)
  expect_equal(ans$`proj:bbox`[[1]], c(635577.79, 848882.150, 406.14, 639003.730, 853537.660, 615.26))
})

test_that("remote EPT reads correctly via HTTP",
{
  skip_if_not_installed("httpuv")

  ept_local <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  data_dir <- dirname(ept_local)

  port <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = data_dir)))
  on.exit(httpuv::stopServer(server), add = TRUE)

  url <- paste0("http://127.0.0.1:", port, "/ept.json")

  ans_remote <- exec(reader() + summarise(), on = url)
  ans_local <- exec(reader() + summarise(), on = ept_local)

  expect_equal(ans_remote$npoints, ans_local$npoints)
})

test_that("remote EPT with depth works",
{
  skip_if_not_installed("httpuv")

  ept_local <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  data_dir <- dirname(ept_local)

  port <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = data_dir)))
  on.exit(httpuv::stopServer(server), add = TRUE)

  url <- paste0("http://127.0.0.1:", port, "/ept.json")

  ans_full <- exec(reader() + summarise(), on = url)
  ans_d1 <- exec(reader(depth = 1) + summarise(), on = url)

  expect_equal(ans_d1$npoints, ans_full$npoints)
})

test_that("remote files and EPT endpoints with a query string are read",
{
  skip_if_not_installed("httpuv")

  # A signed URL ends with a query string: the format is in the path, before it. The EPT reader
  # appends the query string of the endpoint to the path of every tile
  data_dir <- system.file("extdata", package = "lasR")
  port <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = data_dir)))
  on.exit(httpuv::stopServer(server), add = TRUE)
  url <- paste0("http://127.0.0.1:", port)

  for (name in c("Example.laz", "example.copc.laz"))
  {
    remote <- exec(reader() + summarise(), on = paste0(url, "/", name, "?token=abc&sig=x.laz1"))
    local <- exec(reader() + summarise(), on = file.path(data_dir, name))
    expect_equal(remote$npoints, local$npoints)
  }

  remote <- exec(reader() + summarise(), on = paste0(url, "/ept-test-multi/ept.json?token=abc"))
  local <- exec(reader() + summarise(), on = file.path(data_dir, "ept-test-multi", "ept.json"))
  expect_equal(remote$npoints, local$npoints)
})

test_that("remote EPT under concurrent_files matches sequential",
{
  skip_if_not_installed("httpuv")
  skip_if_not(has_omp_support())

  # Note: a counting custom app$call handler cannot be used here because
  # httpuv routes app$call through the R event loop, which is blocked by
  # the synchronous lasR exec call (deadlock). Existing remote tests use
  # the C-native staticPaths path for this reason. The metadata-cache
  # invariant (one ept.json fetch per pipeline, not per-chunk) is asserted
  # at the C++ layer via cpp_ept_partition_inspect's tiles_built flag in
  # tests/testthat/test-ept.R; this test verifies the parallel remote path
  # produces identical results to sequential, exercising the same shared
  # HierarchyIndex code paths over HTTP.

  ept_local <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  data_dir <- dirname(ept_local)

  port   <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port,
                                list(staticPaths = list("/" = data_dir)))
  on.exit(httpuv::stopServer(server), add = TRUE)

  url <- paste0("http://127.0.0.1:", port, "/ept.json")

  ans_seq <- with_strategy(sequential(), exec(reader() + summarise(), on = url))
  ans_par <- with_strategy(concurrent_files(4), exec(reader() + summarise(), on = url))

  expect_gt(ans_seq$npoints, 0)
  expect_equal(ans_par$npoints, ans_seq$npoints)
  expect_equal(ans_par$z_histogram, ans_seq$z_histogram)
})

test_that("remote EPT scopes its GDAL tuning to the exec and restores the options",
{
  skip_if_not_installed("httpuv")
  old_env <- unset_ept_gdal_env()
  on.exit(restore_env(old_env), add = TRUE)

  opts <- function(path = "") lasR:::.APITEST$cpp_gdal_options(ept_gdal_keys, path)
  expect_true(all(is.na(opts())))

  ept_local <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  port   <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = dirname(ept_local))))
  on.exit(httpuv::stopServer(server), add = TRUE)

  base  <- paste0("http://127.0.0.1:", port, "/")
  url   <- paste0(base, "ept.json")
  tile  <- paste0("/vsicurl/", base, "ept-data/1-0-0-0.laz")
  other <- "/vsicurl/http://example.invalid/data/raster.tif"

  # While the endpoint is open the tuning applies to its tiles
  during <- lasR:::.APITEST$cpp_ept_gdal_options_while_open(url, ept_gdal_keys, c(tile, other))
  expect_equal(unname(during[, 1]), c("EMPTY_DIR", "YES", "TRUE", "67108864"))

  # Where GDAL can scope an option to a path, directory listing is disabled only under the endpoint
  if (lasR:::.APITEST$cpp_gdal_path_specific_options())
    expect_true(is.na(during[["GDAL_DISABLE_READDIR_ON_OPEN", 2]]))

  # Nothing is left behind once the endpoint is closed
  expect_true(all(is.na(opts())))
  expect_true(all(is.na(opts(tile))))

  old <- get_parallel_strategy()
  on.exit(if (is.null(old)) unset_parallel_strategy() else set_parallel_strategy(old), add = TRUE)

  strategies <- list(sequential())
  if (has_omp_support()) strategies <- c(strategies, list(concurrent_files(2)))

  for (strategy in strategies)
  {
    set_parallel_strategy(strategy)
    ans <- exec(reader() + summarise(), on = url)
    expect_gt(ans$npoints, 0)
    expect_true(all(is.na(opts())))
    expect_true(all(is.na(opts(tile))))
  }
})

test_that("a GDAL option set by the user wins over the remote EPT tuning and stays in control",
{
  skip_if_not_installed("httpuv")
  old_env <- unset_ept_gdal_env()
  on.exit(restore_env(old_env), add = TRUE)

  ept_local <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  port   <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = dirname(ept_local))))
  on.exit(httpuv::stopServer(server), add = TRUE)

  base <- paste0("http://127.0.0.1:", port, "/")
  url  <- paste0(base, "ept.json")
  tile <- paste0("/vsicurl/", base, "ept-data/1-0-0-0.laz")
  opts <- function(path = "") lasR:::.APITEST$cpp_gdal_options(ept_gdal_keys, path)

  Sys.setenv(VSI_CACHE = "FALSE")
  during <- lasR:::.APITEST$cpp_ept_gdal_options_while_open(url, ept_gdal_keys, tile)
  expect_equal(during[["VSI_CACHE", 1]], "FALSE")
  expect_equal(during[["GDAL_DISABLE_READDIR_ON_OPEN", 1]], "EMPTY_DIR")

  exec(reader() + summarise(), on = url)
  expect_equal(opts()[["VSI_CACHE"]], "FALSE")

  # Environment variables set after an EPT read still take effect
  Sys.unsetenv("VSI_CACHE")
  Sys.setenv(GDAL_DISABLE_READDIR_ON_OPEN = "NO")
  expect_true(is.na(opts()[["VSI_CACHE"]]))
  expect_equal(opts(tile)[["GDAL_DISABLE_READDIR_ON_OPEN"]], "NO")
})

test_that("remote EPT tiles are fetched by a few threads that are reused and leave nothing in memory",
{
  skip_if_not_installed("httpuv")

  ept_local <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  port   <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = dirname(ept_local))))
  on.exit(httpuv::stopServer(server), add = TRUE)
  url <- paste0("http://127.0.0.1:", port, "/ept.json")

  old <- Sys.getenv("LASR_EPT_PREFETCH", unset = NA)
  on.exit(if (is.na(old)) Sys.unsetenv("LASR_EPT_PREFETCH") else Sys.setenv(LASR_EPT_PREFETCH = old), add = TRUE)
  staged <- function() lasR:::.APITEST$cpp_ept_staged_tiles()

  # Four tiles, two fetched at a time: a thread fetches more than one tile, so that the
  # connection it has to the server serves the next tile
  Sys.setenv(LASR_EPT_PREFETCH = "2")
  out <- lasR:::.APITEST$cpp_ept_read(url, -1)
  expect_equal(out$npoints, jsonlite::fromJSON(ept_local)$points)
  expect_gte(out$threads, 1L)
  expect_lte(out$threads, 2L)
  expect_length(staged(), 0L)

  # A reader closed while its fetches are in flight frees the tiles they staged
  Sys.setenv(LASR_EPT_PREFETCH = "4")
  out <- lasR:::.APITEST$cpp_ept_read(url, 10)
  expect_equal(out$npoints, 10)
  expect_length(staged(), 0L)

  # and so does a whole run, sequential or not
  strategies <- list(sequential())
  if (has_omp_support()) strategies <- c(strategies, list(concurrent_files(4)))
  for (strategy in strategies)
  {
    ans <- with_strategy(strategy, exec(reader() + summarise(), on = url))
    expect_gt(ans$npoints, 0)
    expect_length(staged(), 0L)
  }
})

test_that("remote EPT tiles staged at once in a directory that does not exist yet are all read",
{
  skip_if_not_installed("httpuv")

  # The fetch threads stage the tiles in /vsimem/lasR_ept/, which does not exist before the first
  # read of a process. GDAL 3.8 to 3.12 makes a missing directory with a stat then a mkdir: of two
  # threads that staged at the same moment, one failed and its tile was skipped with a warning. The
  # directory is removed before each read, so that every read is a first one. With such a GDAL and
  # three cores or more, about one read in 15 lost a tile that way, and the 200 reads below always
  # lost some; with two cores, or another GDAL, the old code can pass this test
  ept_local <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  port   <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = dirname(ept_local))))
  on.exit(httpuv::stopServer(server), add = TRUE)
  url <- paste0("http://127.0.0.1:", port, "/ept.json")

  old <- Sys.getenv("LASR_EPT_PREFETCH", unset = NA)
  on.exit(if (is.na(old)) Sys.unsetenv("LASR_EPT_PREFETCH") else Sys.setenv(LASR_EPT_PREFETCH = old), add = TRUE)
  Sys.setenv(LASR_EPT_PREFETCH = "4")

  removed <- logical(200)
  npoints <- numeric(200)
  for (i in seq_along(npoints))
  {
    removed[i] <- lasR:::.APITEST$cpp_ept_remove_staging_dir()
    npoints[i] <- lasR:::.APITEST$cpp_ept_read(url, -1)$npoints
  }

  # Each read found no directory, and left one for the next to remove
  expect_true(all(removed[-1]))
  expect_equal(sum(npoints != jsonlite::fromJSON(ept_local)$points), 0L)
  expect_length(lasR:::.APITEST$cpp_ept_staged_tiles(), 0L)
})

test_that("a remote EPT tile that cannot be fetched is skipped with a warning that hides the query string",
{
  skip_if_not_installed("httpuv")

  ept_local <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  d <- tempfile("ept-missing-")
  dir.create(d)
  on.exit(unlink(d, recursive = TRUE), add = TRUE)
  file.copy(list.files(dirname(ept_local), full.names = TRUE), d, recursive = TRUE)
  # Not the first tile: the reader opens that one to learn the schema
  unlink(file.path(d, "ept-data", "1-1-1-0.laz"))

  port   <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = d)))
  on.exit(httpuv::stopServer(server), add = TRUE)

  # The query string of a signed URL is a credential
  url <- paste0("http://127.0.0.1:", port, "/ept.json?token=SECRET0123456789")

  capture.output(local <- with_strategy(sequential(), exec(reader() + summarise(), on = file.path(d, "ept.json"))), type = "message")

  strategies <- list(sequential())
  if (has_omp_support()) strategies <- c(strategies, list(concurrent_files(4)))
  for (strategy in strategies)
  {
    msg <- capture.output(ans <- with_strategy(strategy, exec(reader() + summarise(), on = url)), type = "message")
    msg <- paste(msg, collapse = "\n")

    expect_match(msg, paste0("Failed to open EPT tile http://127\\.0\\.0\\.1:", port, "/ept-data/1-1-1-0\\.laz"))
    expect_false(grepl("SECRET", msg, fixed = TRUE))
    expect_false(grepl("token", msg, fixed = TRUE))

    # The other tiles are read, as from the same endpoint on disk
    expect_equal(ans$npoints, local$npoints)
    expect_length(lasR:::.APITEST$cpp_ept_staged_tiles(), 0L)
  }
})

test_that("a remote EPT tile that ends early is an R error, and the reader leaves nothing in memory",
{
  skip_if_not_installed("httpuv")

  # A remote tile is fetched whole into /vsimem/ by a pooled thread and decoded where the points
  # are read. LASlib throws when the tile ends early: the run ends with an R error that names the
  # tile, not its copy in memory, and the tiles staged in memory are freed
  ept_local <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  d <- tempfile("ept-truncated-")
  dir.create(d)
  on.exit(unlink(d, recursive = TRUE), add = TRUE)
  file.copy(list.files(dirname(ept_local), full.names = TRUE), d, recursive = TRUE)
  tile <- file.path(d, "ept-data", "1-1-0-0.laz")
  bytes <- readBin(tile, "raw", n = file.size(tile))
  writeBin(bytes[seq_len(round(length(bytes) * 0.7))], tile)

  port   <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = d)))
  on.exit(httpuv::stopServer(server), add = TRUE)
  url <- paste0("http://127.0.0.1:", port, "/ept.json?token=SECRET0123456789")

  strategies <- list(sequential(), concurrent_points(2))
  if (has_omp_support()) strategies <- c(strategies, list(concurrent_files(2)))
  for (strategy in strategies)
  {
    err <- tryCatch(suppressWarnings(with_strategy(strategy, exec(reader() + summarise(), on = url))), error = function(e) e)
    expect_s3_class(err, "error")
    expect_match(conditionMessage(err), paste0("for 'http://127\\.0\\.0\\.1:", port, "/ept-data/1-1-0-0\\.laz'"))
    expect_false(grepl("/vsimem/", conditionMessage(err), fixed = TRUE))
    expect_false(grepl("SECRET", conditionMessage(err), fixed = TRUE))
    expect_length(lasR:::.APITEST$cpp_ept_staged_tiles(), 0L)
  }
})

test_that("a remote EPT endpoint whose first tile cannot be read is an error without the query string",
{
  skip_if_not_installed("httpuv")

  ept_local <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
  d <- tempfile("ept-broken-")
  dir.create(d)
  on.exit(unlink(d, recursive = TRUE), add = TRUE)
  file.copy(list.files(dirname(ept_local), full.names = TRUE), d, recursive = TRUE)
  for (f in list.files(file.path(d, "ept-data"), full.names = TRUE))
    writeLines(rep("this is not a LAZ file", 100), f)

  port   <- httpuv::randomPort()
  server <- httpuv::startServer("127.0.0.1", port, list(staticPaths = list("/" = d)))
  on.exit(httpuv::stopServer(server), add = TRUE)

  # The query string of a signed URL is a credential
  url <- paste0("http://127.0.0.1:", port, "/ept.json?token=SECRET0123456789")
  err <- tryCatch(suppressWarnings(exec(reader() + summarise(), on = url)), error = function(e) e)
  expect_s3_class(err, "error")
  expect_match(conditionMessage(err), paste0("cannot read the tile http://127\\.0\\.0\\.1:", port, "/ept-data/1-0-0-0\\.laz"))
  expect_false(grepl("SECRET", conditionMessage(err), fixed = TRUE))
  expect_false(grepl("token", conditionMessage(err), fixed = TRUE))
})
