test_that("empty summary rows retain query order and missing-value semantics",
{
  previous_strategy = get_parallel_strategy()
  on.exit({
    unset_parallel_strategy()
    set_parallel_strategy(previous_strategy)
  }, add = TRUE)
  folder = tempfile("summary-empty-")
  dir.create(folder)
  on.exit(unlink(folder, recursive = TRUE), add = TRUE)
  file = file.path(folder, "points.las")
  points = data.frame(X = rep(c(5, 105, 205), each = 3) + c(-1, 0, 1),
                      Y = rep(c(4, 5, 6), 3),
                      Z = c(0, 1, 2, 10, 12, 14, 20, 22, 24),
                      Classification = rep(c(2L, 7L, 2L), each = 3))
  # Pad the file extent so every populated query lies wholly inside it.
  points = rbind(points, data.frame(X = c(0, 210), Y = c(0, 10),
                                    Z = 100, Classification = 2L))
  exec(write_las(file), on = points, progress = FALSE)

  # The interior gap loads no points; the final query is outside the catalog
  # and is skipped before loading. Deliberately query in reverse spatial order.
  read = reader_circles(c(205, 55, 105, 5, 1000), rep(5, 5), r = 4)
  metrics = c("z_mean", "z_min", "z_max", "z_sum", "z_p95", "count", "z_count")
  strategies = list(sequential())
  if (has_omp_support()) strategies = c(strategies, list(concurrent_files(2)))
  for (strategy in strategies)
  {
    set_parallel_strategy(strategy)
    pipeline = read + summarise(metrics = metrics) +
      delete_points("Classification == 7") + summarise(metrics = metrics)
    ans = exec(pipeline, on = file, buffer = 0, progress = FALSE)
    expect_equal(ans$summary$metrics$z_mean, c(22, NA_real_, 12, 1))
    expect_equal(ans$summary$metrics$count, c(3, 0, 3, 3))
    expect_equal(ans$summary.1$metrics$z_mean, c(22, NA_real_, NA_real_, 1))
    expect_equal(ans$summary.1$metrics$z_min, c(20, NA_real_, NA_real_, 0))
    expect_equal(ans$summary.1$metrics$count, c(3, 0, 0, 3))
    expect_equal(ans$summary.1$metrics$z_count, c(3, 0, 0, 3))
    expect_true(all(is.na(ans$summary.1$metrics[2:3, setdiff(metrics, c("count", "z_count"))])))
    expect_equal(ans$summary$npoints, 9)
    expect_equal(ans$summary.1$npoints, 6)
    # A loaded chunk adds its disc (radius 4 m) to the area, with or without points left
    expect_equal(ans$summary$area, 4 * pi * 16)
    expect_equal(ans$summary.1$area, 4 * pi * 16)
    expect_equal(ans$summary.1$density, 6 / (4 * pi * 16))

    selected = exec(read + summarise(metrics = metrics, filter = "Classification != 7"),
                    on = file, buffer = 0, progress = FALSE)
    expect_equal(selected$metrics, ans$summary.1$metrics)

    filtered_read = reader_circles(c(205, 55, 105, 5), rep(5, 4), r = 4,
                                   filter = "Classification != 7")
    filtered = exec(filtered_read + summarise(metrics = metrics), on = file,
                    buffer = 0, progress = FALSE)
    expect_equal(filtered$metrics, ans$summary.1$metrics)

    empty = exec(read + delete_points("Z >= 0") + summarise(metrics = metrics) +
                   summarise(metrics = metrics), on = file, buffer = 0,
                   progress = FALSE)
    expect_equal(empty$summary$metrics, empty$summary.1$metrics)
    expect_equal(empty$summary$metrics$count, rep(0, 4))
    expect_equal(empty$summary$npoints, 0)
    expect_equal(empty$summary$area, 4 * pi * 16)
    expect_equal(empty$summary$density, 0)
    expect_true(all(is.na(empty$summary$metrics[setdiff(metrics, c("count", "z_count"))])))

    stopped = exec(read + summarise(metrics = "z_mean") +
                     delete_points("Classification == 7") +
                     lasR:::stop_if_outside(0, 0, 10, 10) +
                     summarise(metrics = "z_mean"), on = file, buffer = 0,
                     progress = FALSE)
    expect_equal(stopped$summary$metrics$z_mean, c(22, NA_real_, 12, 1))
    expect_equal(stopped$summary.1$metrics$z_mean, 1)
    # A chunk stopped before the stage adds no row and no area
    expect_equal(stopped$summary$area, 4 * pi * 16)
    expect_equal(stopped$summary.1$area, pi * 16)

    skipped = exec(summarise(metrics = metrics), on = file, noprocess = TRUE,
                    progress = FALSE)
    expect_equal(nrow(skipped$metrics), 0L)
    expect_equal(skipped$npoints, 0)
    expect_equal(skipped$area, 0)
  }
})

test_that("a chunk with no point inside the area of interest makes a row of missing values",
{
  previous_strategy = get_parallel_strategy()
  on.exit({
    unset_parallel_strategy()
    set_parallel_strategy(previous_strategy)
  }, add = TRUE)
  folder = tempfile("summary-aoi-")
  dir.create(folder)
  on.exit(unlink(folder, recursive = TRUE), add = TRUE)
  file = file.path(folder, "points.las")
  points = data.frame(X = rep(c(5, 105, 205), each = 3) + c(-1, 0, 1),
                      Y = rep(c(4, 5, 6), 3),
                      Z = c(0, 1, 2, 10, 12, 14, 20, 22, 24))
  # Pad the file extent so every part of the area of interest lies wholly inside it.
  points = rbind(points, data.frame(X = c(-20, 230), Y = c(-20, 30), Z = 100))
  exec(write_las(file), on = points, progress = FALSE)

  # Each part of the area of interest is a chunk, read in the order given: reverse spatial order.
  # The bounding box of the L-shaped part holds the three points of the middle cluster, but the
  # part itself contains none of them: they lie 2 to 4 m away from it.
  aoi = paste0("MULTIPOLYGON(((200 0, 210 0, 210 10, 200 10, 200 0)), ",
               "((100 0, 110 0, 110 2, 102 2, 102 10, 100 10, 100 0)), ",
               "((0 0, 10 0, 10 10, 0 10, 0 0)))")
  metrics = c("z_mean", "z_min", "z_max", "z_sum", "z_sd", "z_mode", "z_p95", "count", "z_count")
  counts = c("count", "z_count")
  strategies = list(sequential())
  if (has_omp_support()) strategies = c(strategies, list(concurrent_files(2)))
  for (strategy in strategies)
  {
    set_parallel_strategy(strategy)
    # Without a buffer the reader drops the points outside the area of interest: the chunk is loaded
    # empty and the engine ends it before the summary processes it. With a buffer the reader keeps
    # them as buffer points: the summary processes a cloud in which it has nothing to count.
    for (buffer in c(0, 5))
    {
      ans = exec(reader(aoi = aoi) + summarise(metrics = metrics), on = file,
                 buffer = buffer, progress = FALSE)
      expect_equal(nrow(ans$metrics), 3L)
      expect_equal(ans$metrics$count, c(3, 0, 3))
      expect_equal(ans$metrics$z_count, c(3, 0, 3))
      expect_equal(ans$metrics$z_mean, c(22, NA_real_, 1))
      expect_equal(ans$metrics$z_max, c(24, NA_real_, 2))
      expect_true(all(is.na(ans$metrics[2, setdiff(metrics, counts)])))
      expect_false(anyNA(ans$metrics[c(1, 3), ]))
      expect_equal(ans$npoints, 6)
      # Nothing of the middle cluster (Z 10 to 14) is counted in the histogram, in bins of 2 m
      expect_equal(unname(ans$z_histogram), c(2, 1, rep(0, 8), 1, 1, 1))

      # An empty chunk counts in the area like any other chunk: three bounding boxes of 100 m2.
      expect_equal(ans$area, 300)
      expect_equal(ans$density, 6 / 300)

      # The filter of the stage and the area of interest together
      high = exec(reader(aoi = aoi) + summarise(metrics = metrics, filter = "Z > 5"),
                  on = file, buffer = buffer, progress = FALSE)
      expect_equal(high$metrics$count, c(3, 0, 0))
      expect_equal(high$metrics$z_mean, c(22, NA_real_, NA_real_))
      expect_true(all(is.na(high$metrics[2:3, setdiff(metrics, counts)])))
      expect_equal(high$npoints, 3)
      expect_equal(high$area, 300)
    }
  }
})

test_that("memory-sized chunks without points make rows of missing values and keep the area",
{
  previous_strategy = get_parallel_strategy()
  on.exit({
    unset_parallel_strategy()
    set_parallel_strategy(previous_strategy)
  }, add = TRUE)
  folder = tempfile("summary-tiles-")
  dir.create(folder)
  on.exit(unlink(folder, recursive = TRUE), add = TRUE)
  file = file.path(folder, "points.las")
  # Two clusters 44 m apart, and one point at each end of the extent: [0, 60] x [0, 10]
  points = data.frame(X = c(2, 4, 6, 8, 52, 54, 56, 58), Y = 5,
                      Z = c(1, 2, 3, 4, 11, 12, 13, 14))
  points = rbind(points, data.frame(X = c(0, 60), Y = c(0, 10), Z = 100))
  exec(write_las(file), on = points, progress = FALSE)

  query = reader_rectangles(0, 0, 60, 10)
  metrics = c("z_mean", "z_min", "z_max", "z_sum", "z_sd", "z_mode", "z_p95", "count", "z_count")
  counts = c("count", "z_count")
  # Pixel sampling at this resolution declares more memory per square metre than any host holds, so
  # the rectangle is tiled whatever the RAM of the machine (see test-buffer-only-queries.R). No tile
  # can be afforded, so each takes the smallest side there is, twice the buffer: six tiles of 10 m.
  # stop_if_outside() ends every chunk before the sampling, which never runs and allocates nothing.
  unaffordable = stop_if_outside(-1000, -1000, -999, -999) + sampling_pixel(1e-7)
  strategies = list(sequential())
  if (has_omp_support()) strategies = c(strategies, list(concurrent_files(2)))
  for (strategy in strategies)
  {
    set_parallel_strategy(strategy)
    whole = exec(query + summarise(metrics = metrics), on = file, buffer = 5,
                 progress = FALSE)
    expect_equal(nrow(whole$metrics), 1L)

    log = tempfile(fileext = ".log")
    tiled = exec(query + summarise(metrics = metrics) + unaffordable, on = file, buffer = 5,
                 progress = FALSE, log_file = log)
    lines = readLines(log)
    unlink(log)
    skip_if(any(grepl("Chunks not sized", lines)), "the memory of this host is unknown")
    chunks = as.integer(sub(".*Chunks: ", "", grep("Chunks: ", lines, value = TRUE)))
    expect_equal(chunks, 6L)

    # The tiles 2 and 5 read only buffer points of the clusters next to them, and the tiles 3 and 4
    # read no point at all. All four make the same row.
    expect_equal(nrow(tiled$metrics), chunks)
    expect_equal(tiled$metrics$count, c(5, 0, 0, 0, 0, 5))
    expect_equal(tiled$metrics$z_count, c(5, 0, 0, 0, 0, 5))
    expect_equal(tiled$metrics$z_max, c(100, rep(NA_real_, 4), 100))
    expect_equal(tiled$metrics$z_mean, c(22, rep(NA_real_, 4), 30))
    expect_true(all(is.na(tiled$metrics[2:5, setdiff(metrics, counts)])))
    expect_false(anyNA(tiled$metrics[c(1, 6), ]))

    # The tiles partition the rectangle: the empty ones add their own share of its area and nothing
    # else, so the totals are those of the rectangle read as one chunk.
    expect_equal(tiled$npoints, whole$npoints)
    expect_equal(tiled$area, 600)
    expect_equal(tiled$area, whole$area)
    expect_equal(tiled$density, whole$density)
    expect_equal(tiled$pulse_density, whole$pulse_density)
    expect_equal(tiled$z_histogram, whole$z_histogram)
  }
})
