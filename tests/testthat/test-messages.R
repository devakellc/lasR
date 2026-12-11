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
