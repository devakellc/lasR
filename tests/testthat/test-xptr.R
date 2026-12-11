test_that("external pointer works",
{
  f <- system.file("extdata", "Topography.las", package="lasR")

  expect_error(ans <- read_cloud(f, progress = FALSE), NA)

  u = exec(summarise(), on = ans)
  expect_equal(u$npoints, 73403)

  exec(sampling_pixel(2), on = ans)

  u = exec(summarise(), on = ans)
  expect_equal(u$npoints, 17182)

  u = exec(chm(5), on = ans)
  expect_s4_class(u, "SpatRaster")

  u = exec(local_maximum(5), on = ans)
  expect_s3_class(u, "sf")

  rm(ans)
  gc()
})

test_that("the outputs of a point cloud in memory carry its CRS, as those of its file",
{
  # The stages were not given the CRS of a cloud loaded by read_cloud(): its rasters, vectors and
  # summaries had none, and print() named none
  skip_if_not_installed("terra")
  skip_if_not_installed("sf")
  f <- system.file("extdata", "Topography.las", package="lasR")
  p <- rasterize(5, "max") + local_maximum(5) + summarise()
  on_file <- exec(p, on = f)
  cloud <- read_cloud(f, progress = FALSE)
  on_cloud <- exec(p, on = cloud)
  expect_equal(on_cloud$summary$epsg, 2949)
  expect_equal(on_cloud$summary, on_file$summary)
  expect_equal(terra::crs(on_cloud$rasterize), terra::crs(on_file$rasterize))
  expect_equal(terra::values(on_cloud$rasterize), terra::values(on_file$rasterize))
  expect_equal(sf::st_crs(on_cloud$local_maximum), sf::st_crs(on_file$local_maximum))
  expect_output(print(cloud), "Coord. ref.  : NAD83(CSRS) / MTM zone 7", fixed = TRUE)

  # A cloud without CRS has outputs without CRS, as its file
  f <- system.file("extdata", "nocrs.las", package="lasR")
  on_cloud <- exec(summarise(), on = read_cloud(f, progress = FALSE))
  expect_equal(on_cloud, exec(summarise(), on = f))
  expect_equal(on_cloud$epsg, 0)
})
