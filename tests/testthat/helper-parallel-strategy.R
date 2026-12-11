# Evaluates `expr` under the parallel strategy `strategy`. setup.R sets a global strategy and a
# global option has precedence over the `ncores` argument of exec(), which is therefore ignored
# in the tests: a test that compares two strategies has to set them this way.
with_strategy <- function(strategy, expr)
{
  old <- get_parallel_strategy()
  on.exit(if (is.null(old)) unset_parallel_strategy() else set_parallel_strategy(old))
  set_parallel_strategy(strategy)
  force(expr)
}
