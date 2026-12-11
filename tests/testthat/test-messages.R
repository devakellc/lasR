# The messages of lasR are queued by the thread that emits them and printed by the main thread only.
# cpp_test_print(ncores, n, with_main, interrupt) queues n messages per thread of a team of ncores,
# every third one as a warning, and returns the size of the team.

# What lasR printed while evaluating expr: standard output and standard error together, in the order
# they were printed, without the colour codes of the warnings
capture_messages = function(expr)
{
  file = tempfile()
  con = file(file, open = "wt")
  sink(con)
  sink(con, type = "message")

  status = tryCatch(
  {
    expr
    "done"
  },
  interrupt = function(e) "interrupted",
  finally =
  {
    sink(type = "message")
    sink()
    close(con)
  })

  lines = readLines(file, warn = FALSE)
  unlink(file)
  lines = gsub("\033\\[[0-9;]*m", "", lines)

  list(status = status, lines = lines[lines != ""])
}

expected_messages = function(thread, n)
{
  i = seq_len(n) - 1L
  paste0(ifelse(i %% 3L == 2L, "WARNING: ", ""), "thread ", thread, " message ", i)
}

test_that("messages queued by concurrent threads are all printed, each thread in its order",
{
  skip_if_not(has_omp_support())

  n = 500L
  threads = 0L
  out = capture_messages(threads <- lasR:::.APITEST$cpp_test_print(4L, n, TRUE, FALSE))

  expect_equal(out$status, "done")
  expect_length(out$lines, threads * n)

  for (thread in seq_len(threads) - 1L)
  {
    lines = grep(paste0("thread ", thread, " message "), out$lines, fixed = TRUE, value = TRUE)
    expect_equal(lines, expected_messages(thread, n))
  }
})

test_that("messages of a worker thread are printed by the main thread in the order they were queued",
{
  skip_if_not(has_omp_support())

  n = 250L
  threads = 0L
  out = capture_messages(threads <- lasR:::.APITEST$cpp_test_print(2L, n, FALSE, FALSE))

  skip_if(threads < 2L, "OpenMP did not start a second thread")

  expect_equal(out$lines, expected_messages(1L, n))
})

test_that("an interrupt raised by R while it prints neither locks the queue nor loses a message",
{
  skip_if_not(has_omp_support())
  skip_on_os("windows")

  # Rprintf checks for a pending interrupt every 100 calls and jumps to the top level when there
  # is one: 600 of the 900 messages go through Rprintf, so the first call cannot print them all
  n = 900L
  first = capture_messages(
  {
    lasR:::.APITEST$cpp_test_print(2L, n, FALSE, TRUE)
    Sys.sleep(1) # only reached if R did not check for the interrupt while printing
  })

  # If the jump had left the lock of the queue held, this call would never return
  threads = 0L
  second = capture_messages(threads <- lasR:::.APITEST$cpp_test_print(2L, n, FALSE, FALSE))

  skip_if(threads < 2L, "OpenMP did not start a second thread")
  skip_if(length(first$lines) == n, "R did not check for the interrupt while printing")

  expect_equal(first$status, "interrupted")
  expect_equal(second$status, "done")
  expect_lt(length(first$lines), n)

  # What the first call could not print is printed by the second one, before its own messages
  expect_equal(c(first$lines, second$lines), rep(expected_messages(1L, n), 2))
})

test_that("messages of the worker threads are printed before exec() returns",
{
  skip_if_not(has_omp_support())

  f = paste0(system.file(package="lasR"), "/extdata/bcts/")
  f = list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)
  n = length(f)

  # Neither a progress bar nor anything else is printed by the main thread once the files are processed
  out = capture_messages(exec(lasR:::nothing(), on = f, ncores = concurrent_files(4L), verbose = TRUE, progress = FALSE))

  expect_equal(out$status, "done")

  started = grep("^Processing chunk [0-9]+/", out$lines, value = TRUE)
  started = as.integer(sub("^Processing chunk ([0-9]+)/.*$", "\\1", started))
  completed = grep("^Chunk [0-9]+ completed$", out$lines, value = TRUE)
  completed = as.integer(sub("^Chunk ([0-9]+) completed$", "\\1", completed))

  expect_equal(sort(started), seq_len(n))
  expect_equal(sort(completed), seq_len(n))

  # A chunk is processed by one thread: its messages keep their order
  for (i in seq_len(n))
  {
    lines = grep(paste0("^(Processing chunk ", i, "/|Chunk ", i, " completed$)"), out$lines)
    expect_true(length(lines) == 2L && lines[1] < lines[2])
  }
})

test_that("a LASlib warning is printed by the main thread, from one file and from concurrent files",
{
  # LASlib's messages go through a handler that queues them like those of lasR, and LASlib calls it
  # with its own lock released. malformed_extrabytes.las makes the reader print a LASlib warning
  previous_strategy = get_parallel_strategy()
  on.exit({
    unset_parallel_strategy()
    set_parallel_strategy(previous_strategy)
  }, add = TRUE)
  unset_parallel_strategy()

  f = system.file("extdata", "malformed_extrabytes.las", package = "lasR")
  pipe = reader() + nothing(read = TRUE)

  strategies = list(sequential(), concurrent_points(2))
  if (has_omp_support()) strategies = c(strategies, list(concurrent_files(2)))

  for (ncores in strategies)
  {
    out = capture_messages(exec(pipe, on = c(f, f), ncores = ncores))
    expect_equal(out$status, "done")
    expect_true(any(grepl("^WARNING: Malformed file: the Extra Bytes VLR declares", out$lines)))
  }
})

test_that("messages queued by threads that are not OpenMP threads wait for the main thread",
{
  # cpp_test_print_threads(nthreads, n, flush) queues n messages from each of nthreads std::thread,
  # like the threads that fetch the tiles of a remote EPT endpoint, and joins them. Such a thread is
  # thread 0 for OpenMP, like the main thread, and exists in a build without OpenMP too
  n = 200L
  threads = 3L

  # The main thread says nothing: nothing is printed, a std::thread never calls into R
  queued = capture_messages(lasR:::.APITEST$cpp_test_print_threads(threads, n, FALSE))
  expect_equal(queued$status, "done")
  expect_length(queued$lines, 0L)

  # The main thread prints them all, each thread in the order it queued them
  out = capture_messages(lasR:::.APITEST$cpp_test_print_threads(0L, 0L, TRUE))
  expect_equal(out$status, "done")
  expect_length(out$lines, threads * n)

  for (thread in seq_len(threads))
  {
    lines = grep(paste0("thread ", thread, " message "), out$lines, fixed = TRUE, value = TRUE)
    expect_equal(lines, expected_messages(thread, n))
  }
})
