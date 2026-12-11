# The global strategy set in setup.R would override the 'ncores' given to exec(): unset it in this file
strategy = get_parallel_strategy()
unset_parallel_strategy()

read_all = function(on, ncores, filter = "", ...)
{
  pipe = reader(filter = filter) + callback(function(d) list(d), expose = "*", drop_buffer = FALSE, no_las_update = TRUE)
  exec(pipe, on = on, ncores = ncores, ...)
}

laz = local({
  f = system.file("extdata", "Megaplot.las", package = "lasR")
  o = tempfile(fileext = ".laz")
  exec(write_las(o), on = f)
  o
})

test_that("parallel decoding returns the same points in the same order (LAZ)",
{
  a = read_all(laz, sequential())
  b = read_all(laz, concurrent_points(2))
  expect_identical(a, b)
  expect_equal(nrow(a[[1]]), 81590L)
})

test_that("parallel decoding returns the same points in the same order (LAS with LAX)",
{
  f = system.file("extdata", "Megaplot.las", package = "lasR")
  expect_identical(read_all(f, sequential()), read_all(f, concurrent_points(3)))
})

test_that("parallel decoding applies LASlib filters in order",
{
  expect_identical(read_all(laz, sequential(), "-keep_class 2"), read_all(laz, concurrent_points(2), "-keep_class 2"))
  expect_identical(read_all(laz, sequential(), "-keep_every_nth 7"), read_all(laz, concurrent_points(2), "-keep_every_nth 7"))
})

test_that("LASlib transforms are read sequentially",
{
  # A transform may depend on the order of the points: no parallel decoding
  expect_identical(read_all(laz, sequential(), "-translate_z 10"), read_all(laz, concurrent_points(2), "-translate_z 10"))
  expect_identical(read_all(laz, sequential(), "-keep_class 2 -scale_z 2"), read_all(laz, concurrent_points(2), "-keep_class 2 -scale_z 2"))
})

test_that("parallel decoding works with several files and a buffer",
{
  d = tempfile()
  dir.create(d)
  exec(write_las(file.path(d, "*.laz")), on = laz, chunk = 60)
  f = list.files(d, full.names = TRUE)

  expect_identical(read_all(f, sequential()), read_all(f, concurrent_points(2)))
  expect_identical(read_all(f, sequential(), buffer = 5), read_all(f, concurrent_points(2), buffer = 5))
  expect_identical(read_all(f, concurrent_files(2), buffer = 5), read_all(f, concurrent_points(2), buffer = 5))
})

read_with = function(on, ncores, rd, ...)
{
  pipe = rd + callback(function(d) list(d), expose = "*", drop_buffer = FALSE, no_las_update = TRUE)
  exec(pipe, on = on, ncores = ncores, ...)
}

decoding = function(on, rd, ...)
{
  pipe = rd + nothing(read = TRUE)
  x = capture.output(exec(pipe, on = on, ncores = concurrent_points(2), verbose = TRUE, ...))
  unique(grep("Decoding", x, value = TRUE))
}

test_that("parallel decoding reads only the intervals of a LAX index, in the same order",
{
  d = tempfile()
  dir.create(d)
  exec(write_las(file.path(d, "*.laz")), on = laz, chunk = 80)
  f = list.files(d, pattern = "laz$", full.names = TRUE)
  exec(write_lax(), on = f)
  expect_true(all(file.exists(sub("laz$", "lax", f))))

  # Buffered chunks: the neighbour files are partly in the query
  expect_identical(read_with(f, sequential(), reader(), buffer = 10), read_with(f, concurrent_points(2), reader(), buffer = 10))
  expect_true(all(grepl("Decoding with 2 threads", decoding(f, reader(), buffer = 10))))

  # Chunks smaller than the files: a file is both a main file and a neighbour file
  expect_identical(read_with(f, sequential(), reader(), chunk = 50, buffer = 5), read_with(f, concurrent_points(2), reader(), chunk = 50, buffer = 5))

  # Circles and an order dependent filter
  xc = c(684800, 684900, 684950)
  yc = c(5017800, 5017900, 5017990)
  expect_identical(read_with(f, sequential(), reader_circles(xc, yc, 20)), read_with(f, concurrent_points(2), reader_circles(xc, yc, 20)))
  expect_identical(read_with(f, sequential(), reader(filter = "-keep_every_nth 3"), buffer = 10), read_with(f, concurrent_points(2), reader(filter = "-keep_every_nth 3"), buffer = 10))
})

test_that("parallel decoding reads only the intervals of a COPC index, in the same order",
{
  f = system.file("extdata", "Megaplot.las", package = "lasR")
  copc = tempfile(fileext = ".copc.laz")
  exec(write_copc(copc, max_depth = 3, density = "sparse"), on = f)

  # lasR's COPC writer stores a chunk size of 0 (variable chunks for LASzip): it must be decoded in parallel
  expect_true(all(grepl("Decoding with 2 threads", decoding(copc, reader(depth = 1)))))

  for (depth in list(NULL, 0, 1, 2))
    expect_identical(read_with(copc, sequential(), reader(depth = depth)), read_with(copc, concurrent_points(2), reader(depth = depth)))

  xc = c(684800, 684900, 684950)
  yc = c(5017800, 5017900, 5017990)
  expect_identical(read_with(copc, sequential(), reader_circles(xc, yc, 20)), read_with(copc, concurrent_points(2), reader_circles(xc, yc, 20)))
  expect_identical(read_with(copc, sequential(), reader(depth = 1), chunk = 100, buffer = 10), read_with(copc, concurrent_points(2), reader(depth = 1), chunk = 100, buffer = 10))
})

test_that("a truncated file is an R error, not a crash, with every strategy",
{
  f = tempfile(fileext = ".laz")
  file.copy(laz, f)
  size = file.size(laz)
  con = file(f, "r+b")
  bytes = readBin(con, "raw", n = size)
  close(con)
  writeBin(bytes[seq_len(round(size * 0.7))], f)

  pipe = reader() + nothing(read = TRUE)
  expect_error(suppressWarnings(exec(pipe, on = f, ncores = sequential())))
  expect_error(suppressWarnings(exec(pipe, on = f, ncores = concurrent_points(2))))
  expect_error(suppressWarnings(exec(pipe, on = c(f, laz), ncores = concurrent_files(2))))
})

test_that("a file whose header cannot be read is not left open",
{
  # LASlib throws its errors in lasR where LAStools exits: the file must still be closed, or its
  # descriptor leaks and Windows cannot delete it. The open descriptors are those of /proc
  skip_if_not(dir.exists("/proc/self/fd"))
  d = tempfile("unreadable")
  dir.create(d)
  on.exit(unlink(d, recursive = TRUE))
  d = normalizePath(d)
  garbage = file.path(d, "garbage.las")
  writeLines("this is not a LAS file", garbage)
  cut = file.path(d, "cut.las")
  writeBin(readBin(system.file("extdata", "Example.las", package = "lasR"), "raw", 150), cut) # in the middle of the header
  opened = function() sum(startsWith(Sys.readlink(list.files("/proc/self/fd", full.names = TRUE)), d), na.rm = TRUE)

  for (f in c(garbage, cut))
  {
    expect_error(suppressWarnings(exec(summarise(), on = f)))
    try(suppressWarnings(pipeline_plan(summarise(), on = f)), silent = TRUE)
  }
  expect_equal(opened(), 0)
})

# The descriptors this R process holds on the files of directory 'd', from /proc (Linux only: the
# tests below check them where /proc/self/fd exists)
has_proc_fd = dir.exists("/proc/self/fd")
descriptors_on = function(d) sum(startsWith(Sys.readlink(list.files("/proc/self/fd", full.names = TRUE)), d), na.rm = TRUE)

new_dir = function(prefix)
{
  d = tempfile(prefix)
  dir.create(d)
  normalizePath(d)
}

exec_printing = function(pipeline, on)
{
  printed = capture.output(x <- exec(pipeline, on = on, ncores = sequential()), type = "message")
  list(result = x, printed = printed)
}

test_that("a file whose .lax cannot be read is read without its spatial index, and closed",
{
  # The new LASlib throws where the former one printed that it cannot read the .lax: the file
  # collection discarded the file, and the LAS file and its .lax were left open
  d = new_dir("lax")
  on.exit(unlink(d, recursive = TRUE))
  f = file.path(d, "Megaplot.las")
  file.copy(system.file("extdata", "Megaplot.las", package = "lasR"), f)
  lax = readBin(system.file("extdata", "Megaplot.lax", package = "lasR"), "raw", 1e6)

  for (content in list(truncated = lax[seq_len(length(lax) %/% 2)], garbage = charToRaw("garbage, not a LAX file")))
  {
    writeBin(content, file.path(d, "Megaplot.lax"))
    all = exec_printing(reader() + summarise(), f)
    expect_equal(all$result$npoints, 81590)
    expect_true(any(grepl("Megaplot.lax.*The file is read without its spatial index", all$printed)), label = paste(all$printed, collapse = "\n"))
    expect_false(any(grepl("discarded", all$printed)))
    circle = exec_printing(reader_circles(684800, 5017900, 10) + summarise(), f)
    expect_equal(circle$result$npoints, 507)
  }
  if (has_proc_fd) expect_equal(descriptors_on(d), 0)
})

test_that("a tile whose .lax cannot be read stays in the collection",
{
  d = new_dir("laxcoll")
  on.exit(unlink(d, recursive = TRUE))
  file.copy(list.files(system.file("extdata", "bcts", package = "lasR"), pattern = "\\.la[xz]$", full.names = TRUE), d)
  files = list.files(d, pattern = "\\.laz$", full.names = TRUE)
  inside = reader_rectangles(885050, 629500, 885150, 629600) + summarise() # within bcts_2
  expected = exec(inside, on = files, ncores = sequential())$npoints

  lax = file.path(d, "bcts_2.lax")
  bytes = readBin(lax, "raw", file.size(lax))
  writeBin(bytes[seq_len(length(bytes) %/% 2)], lax)

  all = exec_printing(summarise(), files)
  expect_equal(all$result$npoints, 2834350)
  expect_true(any(grepl("bcts_2.lax", all$printed)))
  expect_false(any(grepl("discarded", all$printed)))
  expect_gt(expected, 0)
  expect_equal(exec_printing(inside, files)$result$npoints, expected)
  if (has_proc_fd) expect_equal(descriptors_on(d), 0)
})

test_that("a LAZ file whose embedded index cannot be read is read without it",
{
  d = new_dir("evlrlax")
  on.exit(unlink(d, recursive = TRUE))
  f = file.path(d, "embedded.laz")
  file.copy(laz, f)
  size = file.size(f)
  exec(write_lax(embedded = TRUE), on = f)
  expect_gt(file.size(f), size)
  expect_true(lasR:::is_indexed(f))

  # Cut in the middle of the LAX stored after the points
  bytes = readBin(f, "raw", file.size(f))
  writeBin(bytes[seq_len(size + (length(bytes) - size) %/% 2)], f)

  all = exec_printing(reader() + summarise(), f)
  expect_equal(all$result$npoints, 81590)
  expect_true(any(grepl("embedded.laz.*The file is read without its spatial index", all$printed)), label = paste(all$printed, collapse = "\n"))
  expect_equal(exec_printing(reader_circles(684800, 5017900, 10) + summarise(), f)$result$npoints, 507)
  if (has_proc_fd) expect_equal(descriptors_on(d), 0)
})

test_that("a LASlib error raised once the file is open does not leave it open",
{
  d = new_dir("depth")
  on.exit(unlink(d, recursive = TRUE))
  f = file.path(d, "a.las")
  file.copy(system.file("extdata", "Example.las", package = "lasR"), f)
  z = file.path(d, "c.laz")
  file.copy(system.file("extdata", "Example.laz", package = "lasR"), z)

  # A depth query on a file that is not COPC, LASlib's '-pipe_on' (not supported)
  expect_error(suppressWarnings(exec(reader(depth = 1) + summarise(), on = f)), "COPC")
  expect_error(suppressWarnings(exec(reader(depth = 1) + summarise(), on = z)), "COPC")
  expect_error(suppressWarnings(exec(reader(filter = "-max_depth 1") + summarise(), on = f)), "COPC")
  expect_error(suppressWarnings(exec(reader(filter = "-pipe_on") + summarise(), on = f)), "stdout")
  if (has_proc_fd) expect_equal(descriptors_on(d), 0)
})

test_that("the reader uses threads with concurrent-points only",
{
  pipe = reader() + nothing(read = TRUE)
  x = capture.output(exec(pipe, on = laz, ncores = concurrent_points(2), verbose = TRUE))
  expect_true(any(grepl("Decoding with 2 threads", x)))

  x = capture.output(exec(pipe, on = laz, ncores = sequential(), verbose = TRUE))
  expect_false(any(grepl("Decoding with", x)))
})

test_that("the plan gives the reader the decoding threads execution gives it",
{
  # One file under concurrent_files(2) is one chunk: execution moves the two threads to the points,
  # and the reader decodes with them
  pipe = reader() + nothing(read = TRUE)
  for (ncores in list(concurrent_points(2), concurrent_files(2)))
  {
    plan = pipeline_plan(pipe, on = laz, ncores = ncores)
    expect_equal(plan$processing$effective$concurrent_points, 2)
    x = capture.output(exec(pipe, on = laz, ncores = ncores, verbose = TRUE))
    expect_true(any(grepl("Decoding with 2 threads", x)))
  }

  plan = pipeline_plan(pipe, on = laz, ncores = sequential())
  expect_equal(plan$processing$effective$concurrent_points, 1)
})

# Restore the strategy of setup.R
set_parallel_strategy(strategy)
