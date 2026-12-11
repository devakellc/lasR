test_that("missing edit targets fail in streaming and loaded pipelines",
{
  f <- system.file("extdata", "Example.las", package = "lasR")
  for (loaded in c(FALSE, TRUE))
  {
    pipeline <- edit_attribute("Z > 0", "nonexistent", 18) + summarise()
    if (loaded) pipeline <- classify_with_ivf() + pipeline
    expect_error(exec(pipeline, on = f, progress = FALSE),
                 "No attribute 'nonexistent' found", fixed = TRUE)
  }
})

test_that("edit target validation restarts for every chunk",
{
  directory <- tempfile()
  dir.create(directory)
  on.exit(unlink(directory, recursive = TRUE))
  points <- expand.grid(X = as.numeric(0:2), Y = as.numeric(0:2))
  points$Z <- 1
  first <- exec(add_extrabytes("uchar", "target", "Edit target") +
                  write_las(file.path(directory, "first.las")),
                on = points, progress = FALSE)
  points$X <- points$X + 100
  second <- exec(write_las(file.path(directory, "second.las")),
                 on = points, progress = FALSE)

  for (loaded in c(FALSE, TRUE))
  {
    pipeline <- edit_attribute("Z > 0", "target", 18) + summarise()
    if (loaded) pipeline <- sort_points() + pipeline
    expect_no_error(exec(pipeline, on = first, progress = FALSE))
    # The same worker sees a valid schema followed by a missing target. A
    # successful validation in the first chunk must not mask the second error.
    expect_error(exec(pipeline, on = c(first, second), ncores = sequential(),
                      progress = FALSE), "No attribute 'target' found",
                 fixed = TRUE)
    expect_error(exec(pipeline, on = c(first, second),
                      ncores = concurrent_files(2), progress = FALSE),
                 "No attribute 'target' found", fixed = TRUE)
  }
})

test_that("optional filter attributes retain their existing behavior",
{
  f <- system.file("extdata", "Example.las", package = "lasR")
  for (loaded in c(FALSE, TRUE))
  {
    pipeline <- edit_attribute("nonexistent > 0", "UserData", 18) +
      summarise()
    if (loaded) pipeline <- sort_points() + pipeline
    expect_no_error(exec(pipeline, on = f, progress = FALSE))
  }
})

test_that("valid edits still select and update the intended points",
{
  f <- system.file("extdata", "Example.las", package = "lasR")
  output <- tempfile(fileext = ".las")
  on.exit(unlink(output))
  for (loaded in c(FALSE, TRUE))
  {
    pipeline <- edit_attribute("Z < 975", "UserData", 18) + write_las(output)
    if (loaded) pipeline <- sort_points() + pipeline
    exec(pipeline, on = f, progress = FALSE)
    actual <- exec(callback(function(data) data, expose = "zu",
                            no_las_update = TRUE), on = output,
                   progress = FALSE)
    expect_true(all(actual$UserData[actual$Z < 975] == 18))
    expect_true(all(actual$UserData[actual$Z >= 975] == 32))
  }
})

test_that("a failed edit leaves an in-memory cloud readable from its first point",
{
  f <- system.file("extdata", "Example.las", package = "lasR")
  las <- read_cloud(f, progress = FALSE)
  n <- exec(summarise(), on = las)$npoints
  missing_target <- edit_attribute("Z > 0", "nonexistent", 18)

  # The cloud outlives the failed run: the next pass over it must see every point
  expect_error(exec(missing_target, on = las),
               "No attribute 'nonexistent' found", fixed = TRUE)
  expect_equal(exec(summarise(), on = las)$npoints, n)

  # and a corrected edit must reach the first point too
  expect_error(exec(missing_target, on = las),
               "No attribute 'nonexistent' found", fixed = TRUE)
  exec(edit_attribute("Z > 0", "UserData", 18), on = las)
  actual <- exec(callback(function(data) data, expose = "zu",
                          no_las_update = TRUE), on = las)
  expect_equal(nrow(actual), n)
  expect_true(all(actual$UserData == 18))
})

test_that("an edit target must be shared by every source of a chunk",
{
  ept <- system.file("extdata", "ept-test-multi", "ept.json", package = "lasR")

  # The points of the EPT endpoint in a LAS file with one more attribute. Read together in one
  # chunk, the chunk has every attribute but 'target', whichever source comes first
  las <- tempfile(fileext = ".las")
  on.exit(unlink(las))
  exec(reader() + add_extrabytes("uchar", "target", "Edit target") + write_las(las),
       on = ept, progress = FALSE)

  query <- reader_rectangles(273360, 5274360, 273490, 5274490)
  edit <- function(attribute, on, loaded)
  {
    pipeline <- edit_attribute("Z > 0", attribute, 18) + summarise()
    if (loaded) pipeline <- sort_points() + pipeline
    exec(query + pipeline, on = on, progress = FALSE)
  }

  unshared <- paste("No attribute 'target' found: every source of the chunk must have it",
                    "with the same type, scale and offset")
  for (loaded in c(FALSE, TRUE))
  {
    expect_no_error(edit("target", las, loaded))
    expect_error(edit("target", c(las, ept), loaded), unshared, fixed = TRUE)
    expect_error(edit("target", c(ept, las), loaded), unshared, fixed = TRUE)

    # an attribute that no source has is reported as it is for a single file
    expect_error(edit("nonexistent", c(las, ept), loaded), "No attribute 'nonexistent' found$")

    # and one that every source has is edited
    expect_no_error(edit("UserData", c(las, ept), loaded))
  }
})
