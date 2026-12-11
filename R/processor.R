#' Process the pipeline
#'
#' Process the pipeline. Every other functions of the package do nothing. This function must be
#' called on a pipeline in order to actually process the point-cloud. To process in parallel using
#' multiple cores, refer to the \link{multithreading} page.
#'
#' By default, files are treated as spatial tiles: overlapping files and neighbours needed for
#' buffering may contribute points to each job. For separate acquisitions of the same area, use
#' `with = list(independent_files = TRUE)` to process each file using only its own points.
#' See [set_exec_options()] for restrictions and output naming.
#'
#' @param pipeline a pipeline. A serie of stages called in order
#' @param on Can be the paths of the files to use, the path of the folder in which the files are stored,
#' the path to a [virtual point cloud](https://www.lutraconsulting.co.uk/blog/2023/06/08/virtual-point-clouds/)
#' file or a `data.frame` containing the point cloud. It supports also a `LAScatalog` or a `LAS` objects
#' from `lidR`. It supports PCD, LAS, LAZ file formats.
#' @param with list. A list of options to control how the pipeline is executed. This includes options to
#' control parallel processing, progress bar display, tile buffering and so on. See \link{set_exec_options}
#' for more details on the available options.
#' @param ... The processing options can be explicitly named and passed outside the `with` argument.
#' See \link{set_exec_options}
#'
#' @section Checkpoint and resume:
#' Use `checkpoint = "new-directory"` to record completed chunks of a supported
#' pipeline that writes separate output files. The checkpoint directory must not
#' exist on a fresh run. Create the output parent directories first, use exactly
#' one `*` in each output filename, and choose output paths that do not exist.
#' Outputs must be outside the checkpoint directory and directories passed as input.
#'
#' After an interruption, rebuild the same pipeline and use the same checkpoint
#' with `resume = TRUE`. Input contents and paths, output paths, pipeline settings,
#' chunking, buffering, `independent_files`, processing strategy, core counts,
#' engine binary, and GDAL version must remain unchanged. Rebuilt stage identifiers
#' do not prevent reuse.
#' Completed chunks are reused only after their output checksums are verified;
#' unfinished chunks and chunks with missing or modified outputs run again.
#' Chunks that are sized on the available memory (spatial queries without `chunk`)
#' are planned once: the first run records what it sized them on, and a resume
#' rebuilds the same chunks whatever memory it finds.
#'
#' Set `noread = TRUE` to return the complete ordered output paths, including
#' those completed by an earlier execution. Empty chunks are recorded without
#' inventing output files. Input and completed-output checksums add disk I/O on
#' every start. See [set_exec_options] for defaults and supported workflows.
#'
#' @seealso [multithreading] [set_exec_options]
#' @examples
#' \dontrun{
#' f <- paste0(system.file(package="lasR"), "/extdata/bcts/")
#' f <- list.files(f, pattern = "(?i)\\.la(s|z)$", full.names = TRUE)
#'
#' read <- reader_las()
#' tri <- triangulate(15)
#' dtm <- rasterize(5, tri)
#' lmf <- local_maximum(5)
#' met <- rasterize(2, "imean")
#' pipeline <- read + tri + dtm + lmf + met
#' ans <- exec(pipeline, on = f, with = list(progress = TRUE))
#'
#' # A separate file for each chunk, with a persistent checkpoint.
#' job <- tempfile("lasr-job-")
#' dir.create(job)
#' dir.create(file.path(job, "outputs"))
#' input <- system.file("extdata", "Example.las", package = "lasR")
#' output <- file.path(job, "outputs", "*.laz")
#' options <- list(checkpoint = file.path(job, "checkpoint"),
#'                 ncores = sequential(), noread = TRUE)
#' first <- exec(write_las(output), on = input, with = options)
#' options$resume <- TRUE
#' resumed <- exec(write_las(output), on = input, with = options)
#' stopifnot(identical(first, resumed))
#' }
#' @md
#' @export
exec = function(pipeline, on, with = NULL, ...)
{
  # String to a file. Special case for experimental lasRui: github.com/r-lidar/lasRui
  # No documented, experimental, very hacky
  if (is.character(pipeline))
  {
    with = parse_options(on, with, ...)
    if (!file.exists(pipeline))
      stop("File does not exist")

    file_content <- readLines(pipeline, warn = FALSE)
    processed_content <- lapply(file_content, interpolate_R_expression)
    processed_content <- do.call(c, processed_content)
    json_file <- tempfile(fileext = ".json")
    writeLines(processed_content, json_file)
    with$progress_file = tempfile(fileext = ".tmp")
  }
  # Normal case
  else
  {
    prepared <- prepare_pipeline(pipeline, on, with, ...)
    with <- prepared$options
    json_file <- .APIOPERATIONS$generate_json(prepared$pipeline, prepared$on, with)
  }

  ans  <- .APIOPERATIONS$excecute_pipeline(json_file)

  if (!with$noread) ans <- read_as_common_r_object(ans)
  ans <- Filter(Negate(is.null), ans)
  names(ans) <- make.names(names(ans), unique = TRUE)

  if (length(ans) == 0)
    return(NULL)
  else if (length(ans) == 1L)
    return(ans[[1]])
  else
    return(ans)
}

prepare_pipeline = function(pipeline, on, with = NULL, ..., allow_no_input = FALSE)
{
  if (!methods::is(pipeline, "PipelinePtr"))
    stop("'pipeline' must be a PipelinePtr object")

  # Keep the original pipeline's callback attributes and all input payloads alive.
  # Their addresses, rather than their contents, are passed to the C++ parser.
  keepalive <- list(pipeline = pipeline, input = on)
  options <- parse_options(on, with, ...)
  on_is_valid <- FALSE

  if (is.null(on) && allow_no_input)
  {
    on <- character()
    on_is_valid <- TRUE
  }
  else if (is.character(on))
  {
    stopifnot(length(on) > 0)
    is_remote <- grepl("^https?://|^/vsi", on)
    on[!is_remote] <- normalizePath(on[!is_remote], mustWork = FALSE)
    on_is_valid <- TRUE
  }

  # R compatibility readers refer to data frames and clouds by address.
  if (methods::is(on, "LAS") || is.data.frame(on))
  {
    accuracy <- c(0, 0, 0)

    if (methods::is(on, "LAS"))
    {
      accuracy <- c(on@header@PHB[["X scale factor"]], on@header@PHB[["Y scale factor"]], on@header@PHB[["Z scale factor"]])
      crs <- on@crs$wkt
      on <- on@data
      attr(on, "accuracy") <- accuracy
      attr(on, "crs") <- crs
    }

    dataframe <- on
    on <- character()

    crs <- attr(dataframe, "crs")
    if (is.null(crs)) crs <- ""
    if (!is.character(crs) & length(crs != 1)) stop("The CRS of this data.frame is not a WKT string")

    acc <- attr(dataframe, "accuracy")
    if (is.null(acc)) acc <- c(0, 0, 0)
    if (!is.numeric(acc) & length(acc) != 3L) stop("The accuracy of this data.frame is not valid")

    keepalive$dataframe <- dataframe
    addr <- .APIOPERATIONS$get_address(dataframe)
    pipeline <- .APIOPERATIONS$cast_pipeline_to_dataframe_compatible(pipeline, addr, crs, accuracy)
    on_is_valid <- TRUE
  }

  if (methods::is(on, "LAScatalog"))
  {
    on <- on$filename
    is_remote <- grepl("^https?://|^/vsi", on)
    on[!is_remote] <- normalizePath(on[!is_remote], mustWork = FALSE)
    on_is_valid <- TRUE
  }

  if (methods::is(on, "lasrcloud"))
  {
    xptr <- on[[1]]
    on <- character()
    keepalive$xptr <- xptr
    addr <- .APIOPERATIONS$get_address(xptr)
    pipeline <- .APIOPERATIONS$cast_pipeline_to_xptr_compatible(pipeline, addr)
    on_is_valid <- TRUE
  }

  if (!on_is_valid) stop("Invalid argument 'on'.")

  list(pipeline = pipeline, on = on, options = options, keepalive = keepalive)
}

read_as_common_r_object = function(ans)
{
  nothing <- function(x) { return(x) }
  rreader <- if (system.file(package='terra') != "") terra::rast else nothing
  vreader <- if (system.file(package='sf') != "") sf::read_sf else nothing
  preader <- nothing

  ans <- lapply(ans, function(x)
  {
    if (is.character(x))
    {
      pos <- regexpr("\\.([[:alnum:]]+)$", x)
      ext <- ifelse(pos > -1L, substring(x, pos + 1L), "")
      if (length(ext) == 1)
      {
        if (ext %in% c("tif", "tiff", "jpg", "jpeg", "png", "gif", "bmp", "jp2", "ecw", "sid", "kml", "kmz", "gdb", "vrt", "dxf"))
        {
          return(rreader(x))
        }
        else if (ext %in% c("bna", "csv", "e00", "fgb", "gdb", "geojson", "gml", "gmt", "gpkg", "gps", "gpx", "gtm", "gxt", "jml", "kml", "map", "mdb", "nc", "ods", "osm", "pbf", "shp", "sqlite", "vdv", "xls", "xlsx"))
        {
          return(vreader(x, as_tibble = FALSE))
        }
        else if (ext %in% c("las", "laz"))
        {
          return(preader(x))
        }
        else
        {
          return(x)
        }
      }
      else
      {
        return(x)
      }
    }
    else
    {
      return(x)
    }
  })

  return(ans)
}

parse_options = function(on, with, ...)
{
  dots <- list(...)

  # Default
  buffer <- 0
  chunk <- 0
  independent_files <- FALSE
  progress <- FALSE
  ncores <- concurrent_points(half_cores())
  noprocess <- NULL
  verbose <- FALSE
  noread <- FALSE
  profile_file <- ""
  progress_file <- ""
  log_file <- ""
  checkpoint <- ""
  resume <- FALSE

  # Explicit options
  if (!is.null(dots[["buffer"]])) buffer <- dots[["buffer"]]
  if (!is.null(dots[["chunk"]]))  chunk <- dots[["chunk"]]
  if (!is.null(dots[["independent_files"]])) independent_files <- dots[["independent_files"]]
  if (!is.null(dots[["progress"]])) progress <- dots[["progress"]]
  if (!is.null(dots[["ncores"]])) ncores <- dots[["ncores"]]
  if (!is.null(dots[["noprocess"]])) noprocess <- dots[["noprocess"]]
  if (!is.null(dots[["verbose"]])) verbose <- dots[["verbose"]]
  if (!is.null(dots[["noread"]])) noread <- dots[["noread"]]
  if (!is.null(dots[["profile_file"]])) profile_file <- dots[["profile_file"]]
  if (!is.null(dots[["progress_file"]])) progress_file <- dots[["progress_file"]]
  if (!is.null(dots[["log_file"]])) log_file <- dots[["log_file"]]
  if (!is.null(dots[["checkpoint"]])) checkpoint <- dots[["checkpoint"]]
  if (!is.null(dots[["resume"]])) resume <- dots[["resume"]]

  # 'with' list has precedence
  if (!is.null(with[["buffer"]])) buffer <- with[["buffer"]]
  if (!is.null(with[["chunk"]]))  chunk <- with[["chunk"]]
  if (!is.null(with[["independent_files"]])) independent_files <- with[["independent_files"]]
  if (!is.null(with[["progress"]])) progress <- with[["progress"]]
  if (!is.null(with[["ncores"]]))  ncores <- with[["ncores"]]
  if (!is.null(with[["noprocess"]])) noprocess <- with[["noprocess"]]
  if (!is.null(with[["verbose"]])) verbose <- with[["verbose"]]
  if (!is.null(with[["noread"]])) noread <- with[["noread"]]
  if (!is.null(with[["profile_file"]])) profile_file <- with[["profile_file"]]
  if (!is.null(with[["progress_file"]])) progress_file <- with[["progress_file"]]
  if (!is.null(with[["log_file"]])) log_file <- with[["log_file"]]
  if (!is.null(with[["checkpoint"]])) checkpoint <- with[["checkpoint"]]
  if (!is.null(with[["resume"]])) resume <- with[["resume"]]

  if (!missing(on))
  {
    # If 'on' is a LAScatalog it has the precedence on the 'with' list
    if (methods::is(on, "LAScatalog"))
    {
      chunk <- on@chunk_options[["size"]]
      buffer <- on@chunk_options[["buffer"]]
      alignment <- on@chunk_options[["alignment"]]
      progress <- on@processing_options[["progress"]]
      processed <- on[["processed"]]
      if (!is.null(processed)) noprocess <- !processed
      if (on@input_options[["filter"]] != "")
        warning(
          paste0(
            "This LAScatalog has filter = \"",
            on@input_options[["filter"]],
            "\" but this option is not automatically propagated to the 'reader_las()' stage."
          ),
          call. = FALSE,
          immediate. = TRUE
        )
    }
  }

  strategy <- ncores
  ncores <- as.integer(strategy)
  modes <- c("sequential", "concurrent-points", "concurrent-files", "nested")
  mode <- attr(strategy, "strategy")
  if (is.null(mode)) mode = "concurrent-files"
  mode <- match.arg(mode, modes)

  # Global options have precedence on everything
  if (!is.null(LASROPTIONS[["buffer"]])) buffer <- LASROPTIONS[["buffer"]]
  if (!is.null(LASROPTIONS[["chunk"]]))  chunk <- LASROPTIONS[["chunk"]]
  if (!is.null(LASROPTIONS[["independent_files"]])) independent_files <- LASROPTIONS[["independent_files"]]
  if (!is.null(LASROPTIONS[["progress"]])) progress <- LASROPTIONS[["progress"]]
  if (!is.null(LASROPTIONS[["ncores"]])) ncores <- LASROPTIONS[["ncores"]]
  if (!is.null(LASROPTIONS[["strategy"]])) mode <- LASROPTIONS[["strategy"]]
  if (!is.null(LASROPTIONS[["verbose"]])) verbose <- LASROPTIONS[["verbose"]]
  if (!is.null(LASROPTIONS[["noread"]])) noread <- LASROPTIONS[["noread"]]
  if (!is.null(LASROPTIONS[["progress_file"]])) progress_file <- LASROPTIONS[["progress_file"]]
  if (!is.null(LASROPTIONS[["log_file"]])) log_file <- LASROPTIONS[["log_file"]]
  if (!is.null(LASROPTIONS[["checkpoint"]])) checkpoint <- LASROPTIONS[["checkpoint"]]
  if (!is.null(LASROPTIONS[["resume"]])) resume <- LASROPTIONS[["resume"]]

  if (!has_omp_support())
  {
    user_ncores <- !is.null(dots[["ncores"]]) || !is.null(with[["ncores"]]) || !is.null(LASROPTIONS[["ncores"]])
    msg <- "This version of lasR has no OpenMP support: only LAZ decoding is parallelized"

    if (mode %in% c("concurrent-files", "nested"))
    {
      if (ncores[1] > 1) warning(paste0(msg, ". Using 'concurrent-points' strategy instead of '", mode, "'"), call. = FALSE)
      ncores <- ncores[1]
      mode <- "concurrent-points"
    }
    else if (mode == "concurrent-points" && ncores[1] > 1 && user_ncores)
    {
      warning(msg, call. = FALSE)
    }
  }

  stopifnot(is.numeric(buffer))
  stopifnot(is.numeric(chunk))
  stopifnot(is.logical(independent_files), length(independent_files) == 1L,
            !is.na(independent_files))
  if (independent_files && (buffer != 0 || chunk != 0))
    stop("independent_files requires buffer = 0 and chunk = 0")
  stopifnot(is.logical(progress))
  stopifnot(is.numeric(ncores))
  stopifnot(is.character(mode))
  stopifnot(is.logical(verbose))
  stopifnot(is.logical(noread))
  stopifnot(is.character(progress_file))
  stopifnot(is.character(log_file))
  stopifnot(is.character(profile_file))
  stopifnot(is.character(checkpoint), length(checkpoint) == 1L, !is.na(checkpoint))
  stopifnot(is.logical(resume), length(resume) == 1L, !is.na(resume))
  if (resume && !nzchar(checkpoint)) stop("resume requires a checkpoint directory")

  ret = list(
    ncores = ncores,
    strategy = mode,
    buffer = buffer,
    progress = progress,
    noprocess = noprocess,
    chunk = chunk,
    independent_files = independent_files,
    noread = noread,
    verbose = verbose,
    profile_file = profile_file,
    progress_file = progress_file,
    log_file = log_file,
    checkpoint = checkpoint,
    resume = resume
  )

  return(ret)
}


#' Set global processing options
#'
#' Set global processing options for the \link{exec} function. By default, pipelines are executed
#' without a progress bar, processing one file at a time sequentially. The following options can be
#' passed to the `exec()` function in four ways. See details.
#'
#' There are 4 ways to pass processing options, and it is important to understand the precedence rules:\cr\cr
#' The first option is by explicitly naming each option. This option is deprecated and used for convenience and
#' backward compatibility.
#' \preformatted{
#' exec(pipeline, on = f, progress = TRUE, ncores = 8)
#' }
#' The second option is by passing a `list` to the `with` argument. This option is more explicit
#' and should be preferred. The `with` argument takes precedence over the explicit arguments.
#' \preformatted{
#' exec(pipeline, on = f, with = list(progress = TRUE, chunk = 500))
#' }
#' The third option is by using a `LAScatalog` from the `lidR` package. A `LAScatalog` already carries
#' some processing options that are respected by the `lasR` package. The options from a `LAScatalog`
#' take precedence.
#' \preformatted{
#' exec(pipeline, on = ctg, ncores = 4)
#' }
#' The last option is by setting global processing options. This has global precedence and is mainly intended
#' to provide a way for users to override options if they do not have access to the `exec()` function.
#' This may happen when a developer creates a function that executes a pipeline internally, and users cannot
#' provide any options.
#' \preformatted{
#' set_exec_options(progress = TRUE, ncores = concurrent_files(2))
#' exec(pipeline, on = f)
#' }
#' @param ncores An object returned by one of `sequential()`, `concurrent_points()`, `concurrent_files()`, or
#' `nested()`. See \link{multithreading}. If `NULL` the default is `concurrent_points(half_cores())`. If
#' a simple integer is provided it corresponds to `concurrent_files(ncores)`.
#' @param buffer numeric. Each file is read with a buffer. The default is NULL, which does not mean that
#' the file won't be buffered. It means that the internal routine knows if a buffer is needed and will
#' pick the greatest value between the internal suggestion and this value.
#' @param progress boolean. Displays a progress bar.
#' @param chunk numeric. By default, the collection of files is processed by file (`chunk = NULL` or `chunk = 0`).
#' It is possible to process in arbitrary-sized chunks. This is useful for e.g., processing collections
#' with large files or processing a massive `copc` file.
#' @param independent_files logical. If `TRUE`, each input file is a separate job and no points from
#' other files are read, even when their extents overlap. The default is `FALSE`: files are treated
#' as spatial tiles and may read overlapping files or neighbours. Independent jobs can still use
#' `concurrent_files()` or `nested()` processing. Automatic buffering is disabled, so algorithms
#' may show edge effects at file boundaries. Requires file input, `buffer = 0`, `chunk = 0`, and a
#' coverage reader (the default); circle, rectangle and polygon readers, `reader(aoi = )` included,
#' are refused, and so is `keep_latest()`, which compares the acquisitions that share a chunk. For a
#' `LAScatalog`, set its chunk size and buffer to zero. Directories and virtual point clouds are
#' expanded into separate file jobs, and an EPT endpoint is one job. A file or an endpoint is never
#' split: the chunks are not sized on the available memory in this mode, so a job reads its whole
#' input. The files may have different CRS: `transform_crs()` reprojects each one from its own.
#' Reader filters and depth limits still apply. Use a writer path containing `*`, such as
#' `"output/*.laz"`, for one output per input file. Inputs that would then write the same file are
#' refused: files with the same name in different folders, or several EPT endpoints, which are all
#' named `ept`. Summary totals and writers without `*` retain their usual aggregation across jobs.
#' A raster written without `*` is the exception: each job writes its own extent in it, so where
#' files overlap the job written last replaces the others.
#' @param ... Additional options, including `checkpoint`, `resume`, and `noread`.
#' See the checkpoint and resume section below.
#' @section Checkpoint and resume:
#' `checkpoint` is a single local directory path. The default, `""`, disables
#' checkpointing. A fresh run creates this directory, which must not already
#' exist; its parent directory and all output parent directories must exist.
#' `resume` is a single logical value, default `FALSE`. Set it to `TRUE` to reuse
#' an existing compatible checkpoint. It requires a nonempty `checkpoint` path.
#' `noread = TRUE` returns file paths rather than automatically reading raster or
#' vector outputs into R objects; its default is `FALSE`.
#'
#' Checkpointing supports immutable local LAS, LAZ, COPC, and PCD inputs, including
#' local VPC catalogs. Every input must be readable: a file that cannot be read
#' fails the job instead of being left out with a warning. Each output filename
#' must contain exactly one `*`, with no wildcard in its parent directory.
#' Supported outputs are LAS, LAZ, COPC, PCD,
#' GeoTIFF, and GeoPackage. Outputs must be outside the checkpoint directory and
#' directories passed as input. A fresh run refuses to overwrite existing outputs.
#'
#' Supported operations include common classification stages, deterministic
#' filters, `keep_latest()`, triangulation, normalization, raster processing, and
#' file writers, read by file or through spatial queries, including the area of
#' interest of `reader_polygons()`.
#' With `independent_files = TRUE` each input file is one chunk, which is never
#' sized on the memory; what that mode refuses is refused before the checkpoint
#' directory is created or locked.
#' Unsupported stages are rejected before output files are created. These include
#' callbacks, summaries and other in-memory results, external raster or matrix
#' loading, stochastic sampling or filters, and tree stages with shared identifiers
#' such as `local_maximum()`, `multichm()`, `region_growing()` and `random_walker()`.
#' `transform_crs()` is unsupported because a reprojection depends on the PROJ grids
#' and settings found when a chunk is processed. Remote inputs, EPT endpoints, alone
#' or mixed with LAS files, and shared merged outputs or mosaics are unsupported.
#'
#' Resume requires the same engine binary and GDAL version, input contents and
#' paths, pipeline and output paths, chunking, buffering, `independent_files`, core
#' counts, and processing strategy: a resume with another `independent_files` value
#' is refused. Rebuilding an equivalent pipeline is supported. Inputs and completed
#' outputs are checksummed on every start; a missing or modified output causes its
#' entire chunk to run again. Keep inputs and the runtime unchanged during a job.
#' The memory may change: chunks sized on it are rebuilt from the record of the
#' first run.
#'
#' Use a local filesystem with reliable atomic file publication and syncing.
#' Only one process can use a checkpoint directory at a time, and each job must
#' own its output paths. Checkpointing does not guarantee recovery after power loss
#' or on network filesystems. See [exec] for a complete start/resume example.
#' Global checkpoint settings take precedence over per-call settings; clear them
#' with `unset_exec_option()` when they are no longer needed.
#' @seealso [multithreading]
#' @export
#' @md
set_exec_options = function(ncores = NULL, progress = NULL, buffer = NULL, chunk = NULL,
                            independent_files = NULL, ...)
{
  if (!is.null(ncores)) stopifnot(is.numeric(ncores))
  if (!is.null(progress)) stopifnot(is.logical(progress))
  if (!is.null(buffer)) stopifnot(is.numeric(buffer))
  if (!is.null(chunk)) stopifnot(is.numeric(chunk))
  if (!is.null(independent_files))
    stopifnot(is.logical(independent_files), length(independent_files) == 1L,
              !is.na(independent_files))

  set_parallel_strategy(ncores)

  dots <- list(...)
  LASROPTIONS$progress <- progress
  LASROPTIONS$chunk <- chunk
  LASROPTIONS$independent_files <- independent_files
  LASROPTIONS$buffer <- buffer
  LASROPTIONS$noread <- dots$noread
  LASROPTIONS$noprocess <- dots$noprocess
  LASROPTIONS$checkpoint <- dots$checkpoint
  LASROPTIONS$resume <- dots$resume
  LASROPTIONS$verbose <- dots$verbose
}

#' @export
#' @rdname set_exec_options
unset_exec_option = function()
{
  LASROPTIONS$progress <- NULL
  LASROPTIONS$chunk <- NULL
  LASROPTIONS$independent_files <- NULL
  LASROPTIONS$buffer <- NULL
  LASROPTIONS$noread <- NULL
  LASROPTIONS$noprocess <- NULL
  LASROPTIONS$checkpoint <- NULL
  LASROPTIONS$resume <- NULL
  LASROPTIONS$verbose <- NULL
}

write_json = function(config)
{
  # convert R object (rasterize, callback) into pointer addresses for JSON serialization
  for (i in seq_along(config$pipeline))
  {
    stage <- config$pipeline[[i]]

    if (stage$algoname == "callback")
    {
      stage$fun <- address(stage$fun)
      stage$args <- address(stage$args)
    }
    else if (stage$algoname == "aggregate")
    {
      stage$call <- address(stage$call)
      stage$env <- address(stage$env)
    }
    else if (stage$algoname == "reader" || stage$algoname == "build_catalog")
    {
      if (!is.null(stage$dataframe))
        stage$dataframe = address(stage$dataframe)

      if (!is.null(stage$externalptr))
        stage$externalptr = address(stage$externalptr)
    }

    config$pipeline[[i]] <- stage
  }

  config$pipeline = unname(config$pipeline)

  json = tempfile(fileext = ".json")
  config = toJSON(config)
  write(config, json)

  return(json)
}


