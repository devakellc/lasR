with_independent_file_fixture = function(code)
{
  previous <- as.list(LASROPTIONS)
  on.exit({
    rm(list = ls(LASROPTIONS), envir = LASROPTIONS)
    list2env(previous, envir = LASROPTIONS)
  }, add = TRUE)
  unset_exec_option()
  unset_parallel_strategy()

  root <- tempfile("independent-files-")
  inputs <- file.path(root, "inputs")
  dir.create(inputs, recursive = TRUE)
  on.exit(unlink(root, recursive = TRUE), add = TRUE)
  files <- file.path(inputs, c("survey_2023.las", "survey_2024.las"))
  points <- expand.grid(X = c(0, 1, 2), Y = c(0, 1, 2))
  points$Z <- 3
  points$Intensity <- seq_len(nrow(points))
  points$Classification <- 2L
  for (i in seq_along(files))
  {
    points$Z <- 3 + 100 * (i - 1)
    exec(set_crs(32617) + write_las(files[i]), points, ncores = sequential())
  }
  code(files, root)
}

test_that("independent summaries count each overlapping file once",
{
  with_independent_file_fixture(function(files, root)
  {
    pipeline <- summarise(metrics = c("count", "z_mean", "i_mean"))
    default <- exec(pipeline, files, ncores = sequential(), buffer = 0)
    expect_equal(default$npoints, 36)
    expect_equal(default$metrics$count, c(18, 18))

    strategies <- list(sequential())
    if (has_omp_support())
      strategies <- c(strategies, list(concurrent_files(2), concurrent_points(2), nested(2, 2)))
    for (strategy in strategies)
    {
      ans <- exec(pipeline, files,
                  with = list(independent_files = TRUE, ncores = strategy))
      expect_equal(ans$npoints, 18)
      expect_equal(ans$metrics$count, c(9, 9))
      expect_equal(ans$metrics$z_mean, c(3, 103))
      expect_equal(ans$metrics$i_mean, c(5, 5))
    }

    explicit_default <- exec(pipeline, files, independent_files = FALSE, ncores = sequential())
    expect_equal(explicit_default, default)
  })
})

test_that("independent LAS and LAZ writers preserve each acquisition",
{
  with_independent_file_fixture(function(files, root)
  {
    strategies <- list(sequential())
    if (has_omp_support()) strategies <- c(strategies, list(concurrent_files(2)))
    for (strategy in strategies)
    for (loaded in c(FALSE, TRUE))
    for (extension in c("las", "laz"))
    {
      output <- tempfile(tmpdir = root)
      dir.create(output)
      writer <- write_las(file.path(output, paste0("*.", extension)), keep_buffer = TRUE)
      pipeline <- if (loaded) triangulate() + writer else writer
      log <- tempfile(tmpdir = root)
      ans <- exec(pipeline, files, with = list(independent_files = TRUE,
                  ncores = strategy, log_file = log))
      expect_equal(sort(basename(ans)), sub("las$", extension, basename(files)))
      expect_true(all(file.exists(ans)))
      expect_match(paste(readLines(log), collapse = "\n"), "Buffer: 0.0", fixed = TRUE)
      if (identical(attr(strategy, "strategy"), "concurrent-files"))
        expect_match(paste(readLines(log), collapse = "\n"), "Concurrent files: 2", fixed = TRUE)
      for (i in seq_along(files))
      {
        original <- exec(callback(identity, expose = "xyzi", no_las_update = TRUE),
                         files[i], ncores = sequential())
        rewritten <- exec(callback(identity, expose = "xyzi", no_las_update = TRUE),
                          file.path(output, sub("las$", extension, basename(files[i]))),
                          ncores = sequential())
        expect_equal(rewritten, original)
        expect_equal(nrow(rewritten), 9)
      }
    }

    merged <- file.path(root, "merged.las")
    exec(write_las(merged), files, independent_files = TRUE, ncores = sequential())
    expect_equal(exec(summarise(), merged, ncores = sequential())$npoints, 18)
  })
})

test_that("directories expand into one independent job per file",
{
  with_independent_file_fixture(function(files, root)
  {
    ans <- exec(summarise(metrics = "z_mean"), dirname(files[1]),
                independent_files = TRUE, ncores = sequential())
    expect_equal(ans$npoints, 18)
    # Directory enumeration order is platform dependent.
    expect_equal(sort(ans$metrics$z_mean), c(3, 103))
  })
})

test_that("virtual point clouds preserve their explicit file order",
{
  with_independent_file_fixture(function(files, root)
  {
    vpc <- file.path(root, "surveys.vpc")
    for (file_order in list(seq_along(files), rev(seq_along(files))))
    {
      exec(write_vpc(vpc), files[file_order], ncores = sequential())
      ans <- exec(summarise(metrics = "z_mean"), vpc,
                  independent_files = TRUE, ncores = sequential())
      expect_equal(ans$npoints, 18)
      expect_equal(ans$metrics$z_mean, c(3, 103)[file_order])
    }
  })
})

test_that("independent jobs respect filters and skipped files",
{
  with_independent_file_fixture(function(files, root)
  {
    pipeline <- reader_coverage(filter = "-keep_intensity 5 9") + summarise()
    ans <- exec(pipeline, files, independent_files = TRUE, ncores = sequential())
    expect_equal(ans$npoints, 10)

    ans <- exec(summarise(), files, noprocess = c(FALSE, TRUE),
                independent_files = TRUE, ncores = sequential())
    expect_equal(ans$npoints, 9)
    expect_equal(unname(ans$z_histogram), 9)

    ans <- exec(summarise(), files, noprocess = c(TRUE, TRUE),
                independent_files = TRUE, ncores = sequential())
    expect_equal(ans$npoints, 0)
  })
})

test_that("independent file processing also reads overlapping LAZ and PCD inputs",
{
  with_independent_file_fixture(function(files, root)
  {
    for (extension in c("laz", "pcd"))
    {
      output <- file.path(root, paste0("*.", extension))
      writer <- if (extension == "pcd") write_pcd(output) else write_las(output)
      converted <- exec(writer, files, independent_files = TRUE, ncores = sequential())
      ans <- exec(summarise(metrics = "z_mean"), converted,
                  independent_files = TRUE, ncores = sequential())
      expect_equal(ans$npoints, 18)
      expect_equal(ans$metrics$z_mean, c(3, 103))
    }
  })
})

test_that("LAScatalog spatial options are validated before independent processing",
{
  skip_if_not_installed("lidR")
  with_independent_file_fixture(function(files, root)
  {
    ctg <- eval(parse(text = "lidR::readLAScatalog(files)"))
    ctg@processing_options$progress <- FALSE
    ctg@chunk_options$buffer <- 0
    ctg@chunk_options$size <- 0
    expect_equal(exec(summarise(), ctg, independent_files = TRUE)$npoints, 18)

    ctg@chunk_options$buffer <- 5
    expect_error(exec(summarise(), ctg, independent_files = TRUE, buffer = 0),
                 "independent_files requires buffer = 0 and chunk = 0", fixed = TRUE)
    ctg@chunk_options$buffer <- 0
    ctg@chunk_options$size <- 5
    expect_error(exec(summarise(), ctg, independent_files = TRUE, chunk = 0),
                 "independent_files requires buffer = 0 and chunk = 0", fixed = TRUE)
  })
})

test_that("independent file options retain normal precedence and can be unset",
{
  with_independent_file_fixture(function(files, root)
  {
    ans <- exec(summarise(), files, independent_files = FALSE,
                with = list(independent_files = TRUE, ncores = sequential()))
    expect_equal(ans$npoints, 18)
    set_exec_options(independent_files = TRUE, ncores = sequential())
    ans <- exec(summarise(), files, with = list(independent_files = FALSE))
    expect_equal(ans$npoints, 18)
    set_exec_options(independent_files = FALSE, ncores = sequential())
    ans <- exec(summarise(), files, independent_files = TRUE)
    expect_equal(ans$npoints, 36)
    unset_exec_option()
    expect_null(LASROPTIONS$independent_files)
    expect_equal(exec(summarise(), files)$npoints, 36)
  })
})

test_that("independent file mode rejects incompatible inputs and options",
{
  with_independent_file_fixture(function(files, root)
  {
    for (value in c(-1, 0.5, 10))
    {
      expect_error(exec(summarise(), files, independent_files = TRUE, buffer = value),
                   "independent_files requires buffer = 0 and chunk = 0", fixed = TRUE)
      expect_error(exec(summarise(), files, independent_files = TRUE, chunk = value),
                   "independent_files requires buffer = 0 and chunk = 0", fixed = TRUE)
    }
    for (value in list(1, NA, logical(), c(TRUE, FALSE)))
    {
      expect_error(exec(summarise(), files, independent_files = value), "independent_files")
      expect_error(set_exec_options(independent_files = value), "independent_files")
    }
    queries <- list(reader_circles(1, 1, 1), reader_rectangles(0, 0, 2, 2))
    output <- file.path(root, "invalid.las")
    for (query in queries)
    {
      expect_error(exec(query + write_las(output), files, independent_files = TRUE),
                   "independent_files cannot be combined with spatial-query readers", fixed = TRUE)
      expect_false(file.exists(output))
    }
    points <- data.frame(X = 0:2, Y = 0:2, Z = 0:2)
    expect_error(exec(summarise(), points, independent_files = TRUE),
                 "independent_files requires file input", fixed = TRUE)
  })
})

test_that("independent files are reprojected from their own CRS",
{
  with_independent_file_fixture(function(files, root)
  {
    # The same plot in its native NAD83 / UTM 17N and in EPSG:4326
    f <- system.file("extdata", "Megaplot.las", package = "lasR")
    utm <- file.path(root, "utm.las")
    geo <- file.path(root, "geo.las")
    exec(reader_las() + write_las(utm), on = f, noread = TRUE, ncores = sequential())
    exec(reader_las() + transform_crs(4326) + write_las(geo), on = f, noread = TRUE, ncores = sequential())

    # How far the points of two files are from each other, 0 if they are the same points
    xyz <- function(file) exec(callback(identity, expose = "xyz", no_las_update = TRUE), file, ncores = sequential())
    distance <- function(a, b)
    {
      a <- xyz(a)
      b <- xyz(b)
      if (!identical(dim(a), dim(b))) return(Inf)
      max(abs(as.matrix(a) - as.matrix(b)))
    }
    reproject <- function(on, name, strategy)
    {
      output <- file.path(root, name)
      dir.create(output)
      exec(transform_crs(26917) + write_las(file.path(output, "*.las")), on,
           with = list(independent_files = TRUE, ncores = strategy))
      output
    }

    # What each file gives when it is the only one of the collection
    alone <- c(utm = file.path(reproject(utm, "utm-alone", sequential()), "utm.las"),
               geo = file.path(reproject(geo, "geo-alone", sequential()), "geo.las"))
    for (file in alone) expect_lt(distance(file, f), 0.05)

    # A job carries the CRS of its own file. Without it the second file is reprojected from the
    # CRS of the first one, which leaves its degrees as they are and labels them as metres
    strategies <- list(sequential())
    if (has_omp_support()) strategies <- c(strategies, list(concurrent_files(2)))
    for (i in seq_along(strategies))
    {
      output <- reproject(c(utm, geo), paste0("together-", i), strategies[[i]])
      expect_identical(distance(file.path(output, "utm.las"), alone[["utm"]]), 0)
      expect_identical(distance(file.path(output, "geo.las"), alone[["geo"]]), 0)
    }
  })
})

test_that("inputs with the same name cannot share a wildcard output",
{
  with_independent_file_fixture(function(files, root)
  {
    # Two acquisitions of the same tile, as surveys name their tiles alike
    same <- file.path(root, c("2023", "2024"), "tile.las")
    for (i in seq_along(same))
    {
      dir.create(dirname(same[i]))
      file.copy(files[i], same[i])
    }
    output <- file.path(root, "output")
    dir.create(output)

    # Both jobs would write output/tile.laz: the second one used to overwrite the first
    error <- tryCatch(exec(write_las(file.path(output, "*.laz")), same, independent_files = TRUE),
                      error = function(e) conditionMessage(e))
    expect_match(error, "independent_files: ", fixed = TRUE)
    expect_match(error, "2023/tile.las' and '", fixed = TRUE)
    expect_match(error, "2024/tile.las' would both write '", fixed = TRUE)
    expect_match(error, "output/tile.laz'", fixed = TRUE)

    # Nothing is created, not even the output of a stage that comes before the wildcard
    merged <- file.path(output, "merged.tif")
    pipeline <- rasterize(1, "max", ofile = merged) + write_pcd(file.path(output, "*.pcd"))
    expect_error(exec(pipeline, same, independent_files = TRUE), "would both write")
    expect_error(exec(rasterize(1, "max", ofile = file.path(output, "*.tif")), same, independent_files = TRUE),
                 "would both write")
    expect_length(list.files(output), 0)

    # Without a wildcard the jobs do not compete for a name
    expect_equal(exec(summarise(), same, independent_files = TRUE, ncores = sequential())$npoints, 18)
    merged <- file.path(root, "merged.las")
    exec(write_las(merged), same, independent_files = TRUE, ncores = sequential())
    expect_equal(exec(summarise(), merged, ncores = sequential())$npoints, 18)

    # Neither does a file that is not processed
    ans <- exec(write_las(file.path(output, "*.laz")), same, noprocess = c(FALSE, TRUE),
                independent_files = TRUE, ncores = sequential())
    expect_equal(basename(ans), "tile.laz")
    expect_equal(exec(summarise(metrics = "z_mean"), ans, ncores = sequential())$metrics$z_mean, 3)
  })
})

test_that("independent file mode rejects keep_latest and areas of interest",
{
  with_independent_file_fixture(function(files, root)
  {
    output <- file.path(root, "invalid.las")

    # keep_latest compares acquisitions inside a chunk: independent files never share one
    expect_error(exec(keep_latest(res = 1) + write_las(output), files, independent_files = TRUE),
                 "keep_latest compares the acquisitions that share a chunk", fixed = TRUE)
    expect_false(file.exists(output))

    # An area of interest is a query on the files it overlaps
    aoi <- "POLYGON((-1 -1, 3 -1, 3 3, -1 3, -1 -1))"
    for (query in list(reader_polygons(aoi), reader(aoi = aoi)))
    {
      expect_error(exec(query + write_las(output), files, independent_files = TRUE),
                   "independent_files cannot be combined with spatial-query readers", fixed = TRUE)
      expect_false(file.exists(output))
    }

    # Both still work on the same files when these are read as a spatial collection
    expect_equal(exec(reader_polygons(aoi) + summarise(), files, ncores = sequential())$npoints, 18)
    kept <- exec(reader_polygons(aoi) + keep_latest(res = 1, use_attribute = "Z", window = 10) + summarise(),
                 files, ncores = sequential())
    expect_equal(kept$npoints, 9)
  })
})

test_that("independent files are never tiled on the memory",
{
  with_independent_file_fixture(function(files, root)
  {
    # A fine raster is what makes a chunk too heavy for its memory budget. An independent file
    # stays one job: a tile would read every file it overlaps
    log <- file.path(root, "log.txt")
    ans <- exec(rasterize(0.05, "max") + summarise(), files, noread = TRUE,
                with = list(independent_files = TRUE, ncores = sequential(), log_file = log))
    lines <- paste(readLines(log), collapse = "\n")
    expect_match(lines, "Chunks not sized: independent files", fixed = TRUE)
    expect_match(lines, "Chunks: 2\n", fixed = TRUE)
    expect_equal(ans$summary$npoints, 18)
  })
})

test_that("an EPT endpoint is one independent job",
{
  with_independent_file_fixture(function(files, root)
  {
    ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")
    count <- function(...) exec(summarise(), ..., ncores = sequential())$npoints

    # A LAS file holding the same points as the endpoint, and a second endpoint
    las <- file.path(root, "copy.las")
    exec(reader() + write_las(las), on = ept, noread = TRUE, ncores = sequential())
    other <- file.path(root, "other", "ept.json")
    dir.create(dirname(other))
    file.copy(list.files(dirname(ept), full.names = TRUE), dirname(other), recursive = TRUE)

    # Read as a spatial collection, the file and the endpoint are merged in each other's chunk
    expect_equal(count(c(las, ept)), 2 * (count(las) + count(ept)))
    expect_equal(count(c(las, ept), independent_files = TRUE), count(las) + count(ept))
    expect_equal(count(c(ept, other), independent_files = TRUE), 2 * count(ept))

    # The endpoint is a job named 'ept' next to the one of the file
    output <- file.path(root, "output")
    dir.create(output)
    ans <- exec(write_las(file.path(output, "*.laz")), c(las, ept), independent_files = TRUE,
                ncores = sequential())
    expect_equal(basename(ans), c("copy.laz", "ept.laz"))
    expect_equal(count(ans[1]), count(las))
    expect_equal(count(ans[2]), count(las))

    # Two endpoints are both named 'ept' and cannot share a wildcard output
    unlink(ans)
    expect_error(exec(write_las(file.path(output, "*.laz")), c(ept, other), independent_files = TRUE),
                 "Every EPT endpoint is named 'ept'", fixed = TRUE)
    expect_length(list.files(output), 0)
  })
})
