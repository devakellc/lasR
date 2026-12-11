# Minimal LAS 1.2 / point-format 0 fixtures from issue-320-repro-data.
# Each contains ten points, an unsupported four-byte attribute followed by a
# float Amplitude attribute whose value is 42.5 for every point.
extra_byte_fixtures = c("extra_byte_deprecated.las", "extra_byte_datatype0.las")

test_that("unsupported extra bytes do not shift supported attribute accessors",
{
  for (fixture in extra_byte_fixtures)
  {
    f = system.file("extdata", fixture, package = "lasR")
    data = read_las(f)

    expect_equal(nrow(data), 10L)
    expect_false(any(c("DeprecatedTuple", "RawBytes") %in% names(data)))
    expect_type(data$Amplitude, "double")
    expect_equal(data$Amplitude, rep(42.5, 10))
    expect_equal(data$Intensity, 100:109)
    expect_equal(data$Classification, rep(2L, 10))
    expect_equal(as.integer(data$Withheld), rep(0L, 10))
    expect_equal(as.integer(data$Synthetic), rep(0L, 10))
    expect_equal(as.integer(data$Keypoint), rep(0L, 10))
  }
})

test_that("supported extra bytes survive streaming LAS and LAZ round trips",
{
  for (fixture in extra_byte_fixtures)
  {
    f = system.file("extdata", fixture, package = "lasR")
    expected = read_las(f)

    for (extension in c(".las", ".laz"))
    {
      output = tempfile(fileext = extension)
      pipeline = reader_las() + write_las(output)
      expect_true(lasR:::get_pipeline_info(pipeline)$streamable)
      expect_equal(exec(pipeline, on = f), output)

      actual = read_las(output)
      expect_equal(names(actual), names(expected))
      expect_equal(actual$Amplitude, rep(42.5, 10))
      expect_equal(actual, expected)
      unlink(output)
    }
  }
})

test_that("unsupported extra bytes do not shift the accessors of EPT tiles and mixed chunks",
{
  for (fixture in extra_byte_fixtures)
  {
    f = system.file("extdata", fixture, package = "lasR")

    # A one-tile EPT whose tile is the fixture itself: LASlib tells LAS from LAZ by the header,
    # not by the extension, so the file can be served under the name the EPT layout expects.
    ept_dir = tempfile("ept-extra-bytes-")
    dir.create(file.path(ept_dir, "ept-data"), recursive = TRUE)
    dir.create(file.path(ept_dir, "ept-hierarchy"))
    file.copy(f, file.path(ept_dir, "ept-data", "0-0-0-0.laz"))
    writeLines('{"0-0-0-0": 10}', file.path(ept_dir, "ept-hierarchy", "0-0-0-0.json"))
    writeLines(paste0('{"bounds":[0,0,0,10,10,10],"boundsConforming":[0,0,0,9,9,0.9],"dataType":"laszip",',
                      '"hierarchyType":"json","points":10,"schema":[],"span":128,"version":"1.0.0"}'),
               file.path(ept_dir, "ept.json"))
    ept = file.path(ept_dir, "ept.json")

    # Every tile of an endpoint is read by a reader of its own
    data = read_las(ept)
    expect_equal(nrow(data), 10L)
    expect_false(any(c("DeprecatedTuple", "RawBytes") %in% names(data)))
    expect_equal(data$Amplitude, rep(42.5, 10))
    expect_equal(sort(data$Intensity), 100:109)

    # One chunk with two sources, the LAS file and the endpoint, each with its own accessors
    load = function(data) { return(data) }
    pipeline = reader_rectangles(-1, -1, 10, 10) + callback(load, expose = "*", no_las_update = TRUE)
    data = exec(pipeline, on = c(f, ept))
    expect_equal(nrow(data), 20L)
    expect_false(any(c("DeprecatedTuple", "RawBytes") %in% names(data)))
    expect_equal(data$Amplitude, rep(42.5, 20))
    expect_equal(sort(data$Intensity), rep(100:109, each = 2))

    unlink(ept_dir, recursive = TRUE)
  }
})
