test_that("writelas works",
{
  f = system.file("extdata", "Topography.las", package="lasR")
  o = paste0(tempdir(), "/test.las")
  reader = reader_las(filter = "-keep_first")
  writer = write_las(o)
  u = exec(reader + writer, on = f)

  expect_type(u, "character")
  expect_true(all(file.exists(u)))
  expect_length(u, 1)

  v = exec(summarise(), on = o)

  expect_equal(v$npoints, 53538)
  expect_equal(v$npoints_per_return, c("1" = 53538L))
  expect_equal(v$npoints_per_class, c("1" = 44151L, "2" = 5490L, "9" = 3897L))
})

test_that("writelas writes 4 files",
{
  f = paste0(system.file(package="lasR"), "/extdata/bcts")
  f = list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)

  reader = reader_las(filter = "-keep_first")
  writer = write_las()
  u = exec(reader + writer, on = f)

  f1 = sub(pattern = "(.*)\\..*$", replacement = "\\1", basename(f))
  f1 = paste0(f1, ".las")

  expect_type(u, "character")
  expect_length(u, 4)
  expect_equal(basename(u), f1)
  expect_true(all(file.exists(u)))
})

test_that("writelas writes 4 files with a buffered pipeline",
{
  f = paste0(system.file(package="lasR"), "/extdata/bcts")
  f = list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)
  f = f[1:2]

  reader = reader_las(filter = "-keep_every_nth 10 -keep_first")
  writer = write_las(keep_buffer = F)
  u = exec(reader + writer, on = f, buffer = 50)
  h = exec(hulls(), on = u)

  expect_equal(as.numeric(sum(sf::st_area(h))), 103361.154)

  reader = reader_las(filter = "-keep_every_nth 10 -keep_first")
  writer = write_las(keep_buffer = T)
  u = exec(reader + writer, on = f, buffer = 50)
  h = exec(hulls(), on = u)

  expect_equal(as.numeric(sum(sf::st_area(h))), 122816.069)
})

test_that("writelas writes 1 merged file",
{
  f = paste0(system.file(package="lasR"), "/extdata/bcts")
  f = list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)
  o = paste0(tempdir(), "/test.las")

  reader = reader_las(filter = "-keep_first")
  writer = write_las(o)
  u = exec(reader + writer, on = f)

  expect_type(u, "character")
  expect_length(u, 1)
  expect_true(all(file.exists(u)))

  v = exec(reader_las() + summarise(), on = o)

  expect_equal(v$npoints, 1981696L)
  expect_equal(v$npoints_per_return, c("1" = 1981696L))
  expect_equal(v$npoints_per_class, c("1" = 1899830L, "2" = 81866L))
})

test_that("Cannot overwrite processed file",
{
  file <- system.file("extdata", "MixedConifer.las", package = "lasR")
  pipeline = set_crs(25832) + write_las(ofile = file)
  expect_error(exec(pipeline, on = file), "Cannot override a file used as a source of point-cloud")
})

test_that("writelas allow controlling format",
{
  f = paste0(system.file(package="lasR"), "/extdata/Example.las")
  o = paste0(tempdir(), "/test.las")

  reader = reader_las(filter = "-keep_first")
  writer = write_las(o, version = 1, pdrf = 0)
  u = exec(reader + writer, on = f)

  expect_type(u, "character")
  expect_length(u, 1)
  expect_true(all(file.exists(u)))

  v = exec(reader_las() + summarise(), on = o)

  expect_equal(v$npoints, 26)
  expect_equal(v$npoints_per_return, c("1" = 26))
  expect_equal(v$npoints_per_class, c("1" = 25, "2" = 1))
})


test_that("LAS 1.4 return numbers above 7 are read and written as they are",
{
  previous_strategy = get_parallel_strategy()
  on.exit({
    unset_parallel_strategy()
    set_parallel_strategy(previous_strategy)
  }, add = TRUE)

  # The point formats 6 to 10 store the return number and the number of returns on 4 bits (1 to 15).
  # More than one chunk of LASzip (50000 points), so that the LAZ file is decoded by several threads
  n = 60000L
  i = seq_len(n) - 1L
  points = data.frame(X = i %% 300, Y = i %/% 300, Z = 1, gpstime = as.numeric(i),
                      ReturnNumber = rep(1:15, length.out = n), NumberOfReturns = rep(c(15L, 9L), length.out = n))
  las = tempfile(fileext = ".las")
  laz = tempfile(fileext = ".laz")
  exec(write_las(las, version = 4, pdrf = 6), on = points)
  exec(write_las(laz, version = 4, pdrf = 6), on = points)

  # The bytes written: byte 14 of a record of format 6 holds the return number (bits 0 to 3) and the
  # number of returns (bits 4 to 7)
  con = file(las, "rb")
  raw = readBin(con, "raw", n = file.size(las))
  close(con)
  expect_equal(as.integer(raw[105]), 6L)
  offset = readBin(raw[97:100], "integer", size = 4, endian = "little")
  size = readBin(raw[106:107], "integer", size = 2, signed = FALSE, endian = "little")
  byte14 = as.integer(raw[offset + (seq_len(n) - 1) * size + 15])
  expect_equal(bitwAnd(byte14, 15L), points$ReturnNumber)
  expect_equal(bitwShiftR(byte14, 4L), points$NumberOfReturns)

  unset_parallel_strategy()
  read = reader() + callback(function(d) list(d), expose = "*", no_las_update = TRUE)
  for (f in c(las, laz))
  {
    for (ncores in list(sequential(), concurrent_points(2)))
    {
      d = exec(read, on = f, ncores = ncores)[[1]]
      d = d[order(d$gpstime), ]
      expect_equal(d$ReturnNumber, points$ReturnNumber)
      expect_equal(d$NumberOfReturns, points$NumberOfReturns)
    }
  }

  # The LAZ file was decoded by the threads, which convert the points themselves
  x = capture.output(exec(reader() + nothing(read = TRUE), on = laz, ncores = concurrent_points(2), verbose = TRUE))
  expect_true(any(grepl("Decoding with 2 threads", x)))

  # Written again from what was read
  o = tempfile(fileext = ".las")
  exec(reader() + write_las(o), on = laz, ncores = concurrent_points(2))
  d = exec(read, on = o, ncores = sequential())[[1]]
  d = d[order(d$gpstime), ]
  expect_equal(d$ReturnNumber, points$ReturnNumber)
  expect_equal(d$NumberOfReturns, points$NumberOfReturns)
})

test_that("a class above 31 is written as 0 in point formats 0 to 5 and as it is in formats 6 to 10",
{
  n = 100L
  i = seq_len(n) - 1L
  cls = rep(c(2L, 40L, 5L, 200L), length.out = n)
  points = data.frame(X = i %% 10, Y = i %/% 10, Z = 1, gpstime = as.numeric(i), Classification = cls)
  legacy = tempfile(fileext = ".las")
  extended = tempfile(fileext = ".las")
  exec(write_las(legacy, version = 2, pdrf = 1), on = points)
  exec(write_las(extended, version = 4, pdrf = 6), on = points)

  read = function(f) { d = read_las(f); d[order(d$gpstime), ] }

  # Not the class of the previous point
  expect_equal(read(legacy)$Classification, ifelse(cls > 31L, 0L, cls))
  expect_equal(read(extended)$Classification, cls)
})
