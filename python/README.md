# LASR Python Bindings

Python bindings for the LASR (pronounced "laser") library - a high-performance LiDAR point cloud processing library.

## Overview

The LASR Python bindings provide a clean, Pythonic interface to the powerful LASR C++ library for processing large-scale LiDAR point clouds. The API closely mirrors the R API, ensuring consistency across language bindings.

## Features

- **High Performance**: Direct bindings to optimized C++ code
- **Complete API Coverage**: All LASR stages and operations available
- **Pythonic Interface**: Natural Python syntax with operator overloading
- **Pipeline Processing**: Chain operations for efficient processing
- **Multi-threading Support**: Leverage multiple cores for processing
- **Memory Efficient**: Minimal memory overhead through C++ backend
- **Rich Results**: Access detailed stage outputs and processing statistics
- **Structured Error Handling**: Comprehensive error information and debugging
- **Flexible Input Paths**: Pass a directory/catalog or an iterable of path-like objects; supports LAS, LAZ, COPC, PCD, and EPT formats
- **Remote Data Access**: Stream data from HTTP, S3, Azure, GCS via GDAL virtual filesystems; COPC and EPT support efficient spatial queries over the network
- **Checkpoint and Resume**: Reuse completed chunks of supported local pipelines
  that write separate output files; see the
  [checkpoint guide](../vignettes/checkpoint-resume.Rmd).

## Installation

### Prerequisites

- Python 3.9+
- pybind11
- C++17 compatible compiler
- GDAL (>= 2.2.3)
- GEOS (>= 3.4.0)
- PROJ (>= 4.9.3)

### Build from Source

```bash
cd python
pip install -e .
```

or using setuptools directly:

```bash
cd python
python setup.py build_ext --inplace
```

## Quick Start

```python
import pylasr

# Create a simple processing pipeline
pipeline = (pylasr.info() + 
           pylasr.classify_with_sor(k=10) + 
           pylasr.delete_points(["Classification == 18"]) +
           pylasr.write_las("cleaned.las"))

# Set processing options
pipeline.set_concurrent_points_strategy(4)
pipeline.set_progress(True)

# Execute pipeline (returns rich results)
files = ["input.las", "input2.las"]
result = pipeline.execute(files)
```

## API Structure

### Core Classes

#### `Pipeline`
Container for multiple stages with execution management.

```python
# Create empty pipeline
pipeline = pylasr.Pipeline()

# Add stages
pipeline += pylasr.info()
pipeline += pylasr.classify_with_sor()

# Set processing strategy
pipeline.set_concurrent_files_strategy(2)

# Execute pipeline  
result = pipeline.execute(["file1.las", "file2.las"])
```

### Pipeline Validation and Execution Plans

Inspect a pipeline before processing points or creating output files:

```python
pipeline = pylasr.summarise(metrics=["z_max", "i_mean", "count"])
report = pipeline.plan(["tile1.laz", "tile2.laz"])
print(report["status"])
print(report["processing"])
print(report["diagnostics"])
```

`pipeline.plan(files=None)` and `pipeline.validate(files=None)` return the same
report dictionary. They inspect a copy, so supplying files does not change the
pipeline's configured inputs. Omitting files uses those configured inputs.

Reports include stages, available input metadata, requested and effective
processing settings, chunks, planned output paths, and diagnostics. `status`
is `"valid"`, `"invalid"`, or `"incomplete"`; `valid` is respectively `True`,
`False`, or `None`. Errors make a report invalid. Deferred checks make it
incomplete when no error was found. Warnings may accompany any status.

Planning does not invoke callbacks or download remote inputs. Unknown schemas,
opaque stages, and unavailable bounds remain explicit in the report. Each stage
of the report has `modeled`: a stage or an option the planner has no model for
is named in a deferred `unmodeled_stage` or `unmodeled_option` diagnostic and
the plan is incomplete, never valid. A processing option left at its default
is not such an option. After `set_independent_files(True)` the plan describes
one job per file, read alone and without buffer, and reports what execution
refuses in that mode as errors. A valid
plan confirms the checks performed; it does not guarantee successful execution
or reserve output paths. Review diagnostics and execute with the same inputs
and settings. See the
[complete planning guide](../vignettes/pipeline-plans.Rmd) for checked conditions,
limitations, and R examples.

### Processing Strategies

LASR supports different parallelization strategies:

```python
# Sequential processing
pipeline.set_sequential_strategy()

# Concurrent points (single file, multiple cores)
pipeline.set_concurrent_points_strategy(ncores=4)

# Concurrent files (multiple files, single core each)
pipeline.set_concurrent_files_strategy(ncores=2)

# Nested strategy (multiple files, multiple cores each)
pipeline.set_nested_strategy(ncores1=2, ncores2=4)
```

### Independent files

Files normally form a spatial collection, so overlapping inputs and neighbours
can contribute points to a job. For independent acquisitions of the same area:

```python
pipeline = pylasr.write_las("output/*.laz")
pipeline.set_independent_files(True)
pipeline.set_concurrent_files_strategy(2)
result = pipeline.execute(["survey_2023.las", "survey_2024.las"])
```

Each file supplies one job without neighbours or automatic buffering. Leave
buffer and chunk size at zero and use the default coverage reader; circle,
rectangle and polygon readers (`reader_polygons()`) are refused, and so is
`keep_latest()`, which compares the acquisitions that share a chunk. Algorithms
may have edge effects at file boundaries. Reader filters and depth limits still
apply. An EPT endpoint is one job, and a job always reads its whole file or
endpoint: the chunks are not sized on the available memory. The files may have
different CRS. Use `*` in writer paths for separate outputs: inputs that would
then write the same file (the same file name in two folders, or several EPT
endpoints, all named `ept`) are refused. Summary totals and writers without `*`
still aggregate jobs, except a raster written without `*`, where the job written
last replaces the others where files overlap. Directory and VPC inputs expand
into file jobs. JSON configurations accept `"independent_files": true` in
`processing`.

## Checkpoint and Resume

`Pipeline.set_checkpoint(path, resume=False)` enables checkpoints for supported
pipelines that write one file per chunk. On a fresh run, `path` must not exist,
and every planned output must be absent. Create the output parent directory
first; every output filename must contain exactly one `*`.

```python
from pathlib import Path
import pylasr

inputs = "/data/tiles"
job = Path("/data/cleaned-job")  # Choose a new job location.
outputs = job / "outputs"
outputs.mkdir(parents=True, exist_ok=True)
checkpoint = str(job / "checkpoint")  # Do not create this directory.

def make_pipeline(resume=False):
    pipeline = (
        pylasr.classify_with_sor(k=10)
        + pylasr.delete_points(["Classification == 18"])
        + pylasr.write_las(str(outputs / "*.laz"))
    )
    pipeline.set_concurrent_files_strategy(2)
    pipeline.set_checkpoint(checkpoint, resume=resume)
    return pipeline

result = make_pipeline().execute(inputs)

# After an interruption, rebuild the same pipeline and reuse its checkpoint.
result = make_pipeline(resume=True).execute(inputs)
```

Resume returns the complete ordered file results, including files from chunks
completed earlier. Missing or modified outputs cause the whole chunk to run
again. Keep input contents, paths, pipeline settings, chunking, buffering,
`set_independent_files()`, processing strategy, core counts, engine binary, and
GDAL version unchanged.

With `set_independent_files(True)` each input file is one chunk, never sized on
the available memory, and a resume with the other setting is refused. What that
mode refuses is refused before the checkpoint directory is created or locked.

This initial scope supports local LAS/LAZ/COPC/PCD inputs and local VPC catalogs,
read by file or through spatial queries, including `reader_polygons()`.
Every input must be readable. Remote inputs and EPT endpoints, alone or mixed
with LAS files, are refused.
Callbacks, summaries or other in-memory results, external raster/matrix inputs,
random sampling, shared output files, tree stages with shared identifiers
(`local_maximum()`, `multichm()`, `region_growing()`), and `transform_crs()`
are unsupported; `keep_latest()` is supported. Chunks sized on the available
memory are planned by the first run and rebuilt identically on resume, whatever
memory the resume finds. Inputs and existing completed outputs are checksummed on each
start, which adds disk I/O. See the
[complete guide](../vignettes/checkpoint-resume.Rmd) for supported stages, path
requirements, and filesystem limits.

## Available Stages

### Input/Reading
- `reader()` - Basic point cloud reader
- `reader_coverage()` - Read points from coverage area
- `reader_circles()` - Read points within circular areas
- `reader_rectangles()` - Read points within rectangular areas
- `reader_polygons()` - Read points within arbitrary polygons

`reader_polygons()` takes an `aoi` argument: a WKT `POLYGON`/`MULTIPOLYGON` string, any object
exposing a `wkt` attribute such as a shapely geometry, or nested lists of coordinates. Coordinates
are read in the CRS of the point cloud, no reprojection is performed. The bounding box of each
polygon is queried, exactly like a rectangle of `reader_rectangles()`, and the polygon clips the
points of its own chunk:

```python
aoi = "POLYGON((273357 5274357, 273500 5274357, 273500 5274643, 273357 5274643, 273357 5274357))"
pipeline = pylasr.reader_polygons(aoi=aoi) + pylasr.rasterize(res=2, window=2)

# rings, one more level of nesting for a multipolygon
pipeline = pylasr.reader_polygons(aoi=[[[273357, 5274357], [273500, 5274357], [273500, 5274643], [273357, 5274357]]])

# a multipolygon reads and processes one chunk per part
pipeline = pylasr.reader_polygons(aoi="MULTIPOLYGON(((...)),((...)))") + pylasr.rasterize(res=2, window=2)
```

### Classification & Filtering
- `classify_with_sor()` - Statistical Outlier Removal classification
- `classify_with_ivf()` - Isolated Voxel Filter classification  
- `classify_with_csf()` - Cloth Simulation Filter (ground classification)
- `delete_points()` - Remove points by filter criteria
- `delete_noise()` - Remove noise points (convenience function)
- `delete_ground()` - Remove ground points (convenience function)
- `filter_with_grid()` - Grid-based point filtering
- `keep_latest()` - Keep the most recent acquisition where several overlap

### Point Operations & Attributes
- `edit_attribute()` - Modify point attribute values
- `add_extrabytes()` - Add custom attributes to points
- `add_rgb()` - Add RGB color information
- `remove_attribute()` - Remove attributes from points
- `sort_points()` - Sort points spatially for better performance
- `transform_with()` - Transform points using raster operations

### Sampling & Decimation
- `sampling_voxel()` - Voxel-based point sampling
- `sampling_pixel()` - Pixel-based point sampling
- `sampling_poisson()` - Poisson disk sampling for uniform distribution

### Rasterization & Gridding
- `rasterize()` - Convert points to raster grids (DTM, DSM, CHM, etc.)
- `rasterize_triangulation()` - Rasterize triangulated surfaces
- `focal()` - Apply focal operations on rasters
- `pit_fill()` - Fill pits in canopy height models

### Geometric Analysis & Features
- `geometry_features()` - Compute geometric features (eigenvalues, etc.)
- `local_maximum()` - Find local maxima in point clouds
- `local_maximum_raster()` - Find local maxima in rasters (tree detection)
- `multichm()` - Individual tree detection on a multi CHM
- `triangulate()` - Delaunay triangulation of points  
- `hulls()` - Compute convex hulls

### Segmentation & Tree Detection
- `random_walker()` - Random walker segmentation for tree detection
- `region_growing()` - Region growing segmentation for tree detection

### Data Loading & Transformation
- `load_raster()` - Load external raster data
- `load_matrix()` - Load transformation matrices

### I/O Operations
- `write_las()` - Write LAS/LAZ files
- `write_copc()` - Write Cloud Optimized Point Cloud files
- `write_pcd()` - Write Point Cloud Data files
- `write_vpc()` - Write Virtual Point Cloud catalogs
- `write_lax()` - Write spatial index files

### Coordinate Systems
- `set_crs()` - Set coordinate reference system
- `transform_crs()` - Reproject to a target coordinate reference system

### Information & Analysis  
- `info()` - Get point cloud information and statistics
- `summarise()` - Generate summary statistics

### Utility & Development
- `callback()` - Custom callback functions for advanced processing
- `nothing()` - No-operation stage for debugging
- `stop_if_outside()` - Stop processing if outside bounds
- `stop_if_chunk_id_below()` - Conditional processing based on chunk ID

## Comparison with R API

The Python API closely mirrors the R API structure:

| R | Python |
|---|--------|
| `exec(pipeline, on = files)` | `pipeline.execute(files)` |
| `pipeline_plan(pipeline, on = files)` | `pipeline.plan(files)` |
| `validate_pipeline(pipeline, on = files)` | `pipeline.validate(files)` |
| `pipeline + stage` | `pipeline + stage` |
| `with = list(ncores = 4)` | `pipeline.set_concurrent_points_strategy(4)` |
| `filter = "Z > 10"` | `filter = ["Z > 10"]` |

## Contributing

See the main LASR repository for contribution guidelines.

## License

GPL-3 - see LICENSE file for details.

## Links

- [Main LASR Repository](https://github.com/r-lidar/lasR)
- [LASR Documentation](https://r-lidar.github.io/lasR/)
- [Issue Tracker](https://github.com/r-lidar/lasR/issues)
