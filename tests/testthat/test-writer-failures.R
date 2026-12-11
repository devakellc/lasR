# A writer whose output cannot be finished fails the run with an R error, the error of the first
# writer that failed, and the others are still closed. Cleanup never throws: when two writers
# failed to finish, the second one threw out of ~Engine() while the error of the first unwound the
# stack, and std::terminate() killed R. Each case runs in a child R process, under a file size
# limit where it needs one (a full disk), so that a crash fails the test instead of the test run.

# Runs `code` in a child Rscript, with `limit` KiB as the largest file it may write. SIGXFSZ is
# ignored: a write past the limit fails with EFBIG instead of killing the process. Returns the exit
# status, what the child printed, and the message of the error it caught (see exec_and_report())
run_in_child = function(code, limit = NULL, env = character())
{
  bash = Sys.which("bash")
  if (.Platform$OS.type != "unix" || bash == "") skip("Requires bash and POSIX file size limits")

  script = tempfile(fileext = ".R")
  on.exit(unlink(script))
  lib = dirname(find.package("lasR"))
  writeLines(c(sprintf(".libPaths(c(%s, .libPaths()))", deparse(lib)),
               "suppressMessages(library(lasR))",
               code), script)

  rscript = shQuote(file.path(R.home("bin"), "Rscript"))
  command = paste(rscript, "--vanilla", shQuote(script))
  if (!is.null(limit)) command = sprintf("trap '' XFSZ; ulimit -f %d; %s", limit, command)
  output = suppressWarnings(system2(bash, c("-c", shQuote(command)), stdout = TRUE, stderr = TRUE, env = env))
  status = attr(output, "status")
  output = gsub("\033\\[[0-9;]*m", "", output) # the colours of the warnings
  error = grep("^R_ERROR: ", output, value = TRUE)
  list(status = if (is.null(status)) 0L else status,
       output = paste(output, collapse = "\n"),
       error = sub("^R_ERROR: ", "", error))
}

# The code a child runs: exec(pipeline, on, ...), then a line with the error it caught, if any
exec_and_report = function(pipeline, on, ...)
{
  code = function(x) paste(deparse(x), collapse = " ")
  args = list(...)
  extra = if (length(args)) paste0(", ", paste(names(args), "=", vapply(args, code, ""), collapse = ", ")) else ""
  c(sprintf("p = %s", pipeline),
    sprintf("r = tryCatch({ exec(p, on = %s, progress = FALSE%s); 'RUN_SUCCEEDED' },", code(on), extra),
    "  error = function(e) paste('R_ERROR:', gsub('\\n', ' ', conditionMessage(e))))",
    "cat(r, '\\n')")
}

test_that("two merged LAS or LAZ outputs that cannot be finished fail the run with the first error",
{
  skip_on_cran()
  f = system.file("extdata", "Topography.las", package = "lasR")

  # LAS: the first writer fails to write a point past 64 KiB, and both files are then closed as
  # they are. LAZ: every point is written and both files fail when they are finished: the first
  # one is the error of the run and the second one a warning.
  for (ext in c("las", "laz"))
  {
    d = tempfile("merged-")
    dir.create(d)
    on.exit(unlink(d, recursive = TRUE), add = TRUE)
    d = normalizePath(d)
    a = file.path(d, paste0("a.", ext))
    b = file.path(d, paste0("b.", ext))
    nth = if (ext == "las") 8 else 2
    pipeline = sprintf("reader(filter = '-keep_every_nth %d') + write_las(%s) + write_las(%s)", nth, deparse(a), deparse(b))
    child = run_in_child(exec_and_report(pipeline, f), limit = 64)

    expect_equal(child$status, 0L, info = child$output)
    expect_length(child$error, 1L)
    if (ext == "las")
    {
      expect_match(child$error, "in 'write_las' while processing a point: Failed to write a LAS point", fixed = TRUE, info = child$output)
    }
    else
    {
      expect_match(child$error, paste("in 'write_las' while finishing the output: Failed to finalize LAS output:", a), fixed = TRUE, info = child$output)
      expect_match(child$output, paste("WARNING: in 'write_las' while finishing the output: Failed to finalize LAS output:", b), fixed = TRUE, info = child$output)
    }
  }
})

test_that("two merged COPC outputs that cannot be finished fail the run with the first error",
{
  skip_on_cran()
  # Megaplot.las is written as a single chunk of 81,590 points: past a hierarchy entry limit of
  # 1,000 the experimental writer fails when it finishes the file, and removes it
  f = system.file("extdata", "Megaplot.las", package = "lasR")
  d = tempfile("copc-")
  dir.create(d)
  on.exit(unlink(d, recursive = TRUE), add = TRUE)
  d = normalizePath(d)
  a = file.path(d, "a.copc.laz")
  b = file.path(d, "b.copc.laz")
  pipeline = sprintf("reader() + write_copc(%s, experimental_writer = TRUE) + write_copc(%s, experimental_writer = TRUE)", deparse(a), deparse(b))
  child = run_in_child(exec_and_report(pipeline, f), env = "LASR_COPC_HIERARCHY_ENTRY_LIMIT=1000")

  expect_equal(child$status, 0L, info = child$output)
  expect_length(child$error, 1L)
  expect_match(child$error, "^in 'write_las' while finishing the output: COPC writer failed at close: .* has 81590 points", info = child$output)
  expect_match(child$output, "WARNING: in 'write_las' while finishing the output: COPC writer failed at close: ", fixed = TRUE, info = child$output)
  expect_false(file.exists(a))
  expect_false(file.exists(b))
})

test_that("a COPC file that cannot be written on a full disk says so",
{
  skip_on_cran()
  # LASzip does not report a write that failed: the position of the file went back, and the size
  # of the chunk, negative, read as 18446744073709549736 bytes, more than a hierarchy entry holds
  f = system.file("extdata", "bcts", "bcts_1.laz", package = "lasR")
  skip_if(f == "", "bcts_1.laz not available")
  d = tempfile("copc-")
  dir.create(d)
  on.exit(unlink(d, recursive = TRUE), add = TRUE)
  d = normalizePath(d)
  o = file.path(d, "b.copc.laz")
  child = run_in_child(exec_and_report(sprintf("write_copc(%s, experimental_writer = TRUE)", deparse(o)), f), limit = 64)

  expect_equal(child$status, 0L, info = child$output)
  expect_length(child$error, 1L)
  expect_match(child$error, "^in 'write_las' while finishing the output: COPC writer failed at close: .*could not be written to the output file", info = child$output)
  expect_false(file.exists(o))
})

test_that("a checkpointed chunk whose outputs cannot be written keeps the error of the writer",
{
  skip_on_cran()
  # With one writer and with two: the error is the one of the stage that failed, not one of the
  # cleanup that followed, and the chunk is not receipted
  for (nwriters in 1:2)
  {
    root = tempfile("checkpoint-")
    dir.create(file.path(root, "input"), recursive = TRUE)
    dir.create(file.path(root, "output"))
    on.exit(unlink(root, recursive = TRUE), add = TRUE)
    f = file.path(root, "input", "tile1.las")
    file.copy(system.file("extdata", "Topography.las", package = "lasR"), f)
    outputs = file.path(root, "output", paste0("*_", seq_len(nwriters), ".las"))
    pipeline = paste(c("reader(filter = '-keep_every_nth 8')", sprintf("write_las(%s)", vapply(outputs, deparse, ""))), collapse = " + ")
    code = exec_and_report(pipeline, f, checkpoint = file.path(root, "state"), ncores = quote(sequential()))
    child = run_in_child(code, limit = 64)

    info = paste(nwriters, "writer(s):", child$output)
    expect_equal(child$status, 0L, info = info)
    expect_length(child$error, 1L)
    expect_match(child$error, "^Checkpoint: .*in 'write_las' while processing a point: Failed to write a LAS point", info = info)
    expect_length(list.files(file.path(root, "state", "completed")), 0L)
    expect_length(list.files(file.path(root, "output")), 0L)
  }
})

test_that("a merged raster or vector file that GDAL cannot finish fails the run",
{
  skip_on_cran()
  # GDAL writes the end of a file when it closes it: the directory of a GeoTIFF, the commit of a
  # GeoPackage. A file shared by all the chunks was closed when the pipeline was destroyed, and a
  # failure there went unnoticed: the run succeeded and left a file that cannot be read.
  f = system.file("extdata", "Topography.las", package = "lasR")
  cases = list(list(ext = "tif", stage = "rasterize", pipeline = "rasterize(0.5, 'max', ofile = %s)"),
               list(ext = "gpkg", stage = "hulls", pipeline = "hulls(ofile = %s)"))

  for (case in cases)
  {
    d = tempfile("gdal-")
    dir.create(d)
    on.exit(unlink(d, recursive = TRUE), add = TRUE)
    d = normalizePath(d)

    # What the complete file is, to know how much room it needs: one KiB less fails at the close
    reference = file.path(d, paste0("reference.", case$ext))
    exec(eval(parse(text = sprintf(case$pipeline, deparse(reference)))), on = f, progress = FALSE)
    limit = (file.size(reference) - 1) %/% 1024

    o = file.path(d, paste0("output.", case$ext))
    child = run_in_child(exec_and_report(sprintf(case$pipeline, deparse(o)), f), limit = limit)

    expect_equal(child$status, 0L, info = child$output)
    expect_length(child$error, 1L)
    expect_match(child$error, paste0("in '", case$stage, "' while finishing the output: GDAL failed to finish writing '", o, "'"), fixed = TRUE, info = child$output)
  }
})

test_that("a virtual point cloud file that cannot be written fails the run",
{
  skip_on_cran()
  # The VPC of the four bcts tiles takes about 9 KB, the pipeline the child writes less than 4 KiB.
  # The last bytes of the file are written when it is closed.
  f = list.files(system.file("extdata", "bcts", package = "lasR"), pattern = "\\.laz$", full.names = TRUE)
  d = tempfile("vpc-")
  dir.create(d)
  on.exit(unlink(d, recursive = TRUE), add = TRUE)
  d = normalizePath(d)
  o = file.path(d, "tiles.vpc")
  child = run_in_child(exec_and_report(sprintf("write_vpc(%s)", deparse(o)), f), limit = 4)

  expect_equal(child$status, 0L, info = child$output)
  expect_length(child$error, 1L)
  expect_match(child$error, paste("in 'write_vpc' while processing the catalog: Failed to write file:", o), fixed = TRUE, info = child$output)
})
