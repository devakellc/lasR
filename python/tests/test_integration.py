#!/usr/bin/env python3
"""
Integration tests for pylasr using actual data processing workflows
"""

import os
import glob
import shutil
import struct
import sys
import tempfile
import unittest

import pytest

# Add the parent directory to sys.path to import pylasr
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from test_utils import read_points, read_raster_cells, write_las

try:
    import pylasr

    PYLASR_AVAILABLE = True
except ImportError as e:
    PYLASR_AVAILABLE = False
    IMPORT_ERROR = str(e)


class TestIntegrationWorkflows(unittest.TestCase):
    """Test complete processing workflows"""

    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        # Find example LAS file
        self.example_las = None
        example_paths = [
            "../inst/extdata/Example.las",
            "../../inst/extdata/Example.las",
            "../../../inst/extdata/Example.las",
        ]

        for path in example_paths:
            full_path = os.path.join(os.path.dirname(__file__), path)
            if os.path.exists(full_path):
                self.example_las = full_path
                break

        # Create temporary directory for outputs
        self.temp_dir = tempfile.mkdtemp()

    def tearDown(self):
        """Clean up temporary files"""
        if hasattr(self, "temp_dir") and os.path.exists(self.temp_dir):
            shutil.rmtree(self.temp_dir)

    def test_basic_info_pipeline(self):
        """Test basic info pipeline without actual data"""
        pipeline = pylasr.Pipeline()
        pipeline += pylasr.info()

        # Test JSON export
        json_file = os.path.join(self.temp_dir, "info_pipeline.json")
        result_json = pipeline.write_json(json_file)
        self.assertEqual(result_json, json_file)
        self.assertTrue(os.path.exists(json_file))

        # Test pipeline info
        info = pylasr.pipeline_info(json_file)
        self.assertIsNotNone(info)

    def test_complex_pipeline_creation(self):
        """Test creating complex pipeline without execution"""
        pipeline = pylasr.Pipeline()

        # Add various stages
        pipeline += pylasr.info()
        pipeline += pylasr.classify_with_sor(k=8, m=6)
        pipeline += pylasr.delete_points(["Classification == 18"])
        pipeline += pylasr.classify_with_csf()

        # Add output stage
        output_file = os.path.join(self.temp_dir, "processed.las")
        pipeline += pylasr.write_las(output_file)

        # Test pipeline string representation
        pipeline_str = pipeline.to_string()
        self.assertIn("info", pipeline_str)
        self.assertIn("classify_with_sor", pipeline_str)
        self.assertIn(
            "filter", pipeline_str
        )  # delete_points becomes filter in pipeline string
        self.assertIn("classify_with_csf", pipeline_str)
        self.assertIn("write_las", pipeline_str)

        # Test JSON export
        json_file = os.path.join(self.temp_dir, "complex_pipeline.json")
        pipeline.write_json(json_file)
        self.assertTrue(os.path.exists(json_file))

    def test_dtm_dsm_workflow(self):
        """Test DTM/DSM workflow creation"""
        dtm_file = os.path.join(self.temp_dir, "dtm.tif")
        dsm_file = os.path.join(self.temp_dir, "dsm.tif")

        # Create DTM and DSM pipelines
        dtm_pipeline = pylasr.dtm(1.0, dtm_file)
        dsm_pipeline = pylasr.dsm(0.5, dsm_file)

        # Combine pipelines
        full_pipeline = dtm_pipeline + dsm_pipeline

        # Test pipeline structure
        pipeline_str = full_pipeline.to_string()
        self.assertIn("rasterize", pipeline_str)

        # Test JSON export
        json_file = os.path.join(self.temp_dir, "dtm_dsm_pipeline.json")
        full_pipeline.write_json(json_file)
        self.assertTrue(os.path.exists(json_file))

    def test_sampling_workflow(self):
        """Test point sampling workflow"""
        pipeline = pylasr.Pipeline()

        # Add different sampling methods
        pipeline += pylasr.sampling_voxel(res=2.0, method="random")
        pipeline += pylasr.sampling_pixel(res=1.0, method="max")
        pipeline += pylasr.sampling_poisson(distance=1.5)

        # Add output
        output_file = os.path.join(self.temp_dir, "sampled.las")
        pipeline += pylasr.write_las(output_file)

        # Test pipeline creation
        json_file = os.path.join(self.temp_dir, "sampling_pipeline.json")
        pipeline.write_json(json_file)
        self.assertTrue(os.path.exists(json_file))

    def test_attribute_management_workflow(self):
        """Test attribute management workflow"""
        pipeline = pylasr.Pipeline()

        # Add attribute operations
        pipeline += pylasr.add_attribute("double", "Roughness", "Surface roughness")
        pipeline += pylasr.add_rgb()
        pipeline += pylasr.geometry_features(k=10, r=1.0, features="eigen_values")
        pipeline += pylasr.edit_attribute(["Classification == 1"], "Classification", 6)
        pipeline += pylasr.remove_attribute("GPSTime")

        # Add output
        output_file = os.path.join(self.temp_dir, "with_attributes.las")
        pipeline += pylasr.write_las(output_file)

        # Test pipeline creation
        json_file = os.path.join(self.temp_dir, "attributes_pipeline.json")
        pipeline.write_json(json_file)
        self.assertTrue(os.path.exists(json_file))

    def test_format_conversion_workflow(self):
        """Test format conversion workflow"""
        pipeline = pylasr.Pipeline()

        # Add multiple output formats
        las_file = os.path.join(self.temp_dir, "output.laz")
        pcd_file = os.path.join(self.temp_dir, "output.pcd")
        copc_file = os.path.join(self.temp_dir, "output.copc.laz")
        vpc_file = os.path.join(self.temp_dir, "catalog.vpc")

        pipeline += pylasr.write_las(las_file)
        pipeline += pylasr.write_pcd(pcd_file, binary=True)
        # pipeline += pylasr.write_copc(copc_file, max_depth=10)  # Skip due to validation issue
        pipeline += pylasr.write_vpc(vpc_file)
        pipeline += pylasr.write_lax()

        # Test pipeline creation
        json_file = os.path.join(self.temp_dir, "conversion_pipeline.json")
        pipeline.write_json(json_file)
        self.assertTrue(os.path.exists(json_file))

    def test_pipeline_processing_strategies(self):
        """Test different processing strategies"""
        pipeline = pylasr.Pipeline()
        pipeline += pylasr.info()

        # Test different strategies
        pipeline.set_sequential_strategy()
        pipeline.set_concurrent_points_strategy(4)
        pipeline.set_concurrent_files_strategy(2)
        pipeline.set_nested_strategy(2, 4)

        # Test other options
        pipeline.set_verbose(True)
        pipeline.set_progress(True)
        pipeline.set_buffer(10.0)
        pipeline.set_chunk(1000.0)

        # Test JSON export with options
        json_file = os.path.join(self.temp_dir, "strategy_pipeline.json")
        pipeline.write_json(json_file)
        self.assertTrue(os.path.exists(json_file))

    def test_actual_data_processing(self):
        """Test processing with actual LAS data if available"""
        if not self.example_las:
            self.skipTest("Example LAS file not found")

        # Create simple pipeline
        pipeline = pylasr.Pipeline()
        pipeline += pylasr.info()

        output_file = os.path.join(self.temp_dir, "processed_example.las")
        pipeline += pylasr.write_las(output_file)

        # Set processing options
        pipeline.set_sequential_strategy()
        pipeline.set_verbose(False)  # Keep output clean for tests

        # Test execution (this will actually process data)
        try:
            result = pipeline.execute([self.example_las])
            
            # Validate new result structure
            self.assertIsInstance(result, dict, "Result must be a dictionary")
            self.assertIn('success', result, "Result must have 'success' field")  
            self.assertIn('data', result, "Result must have 'data' field")
            self.assertIn('json_config', result, "Result must have 'json_config' field")
            
            self.assertTrue(result['success'], "Pipeline execution failed")
            self.assertTrue(os.path.exists(output_file), "Output file was not created")
            
            # Validate data structure
            if result['data']:
                self.assertIsInstance(result['data'], list, "Data field must be a list")
        except Exception as e:
            self.fail(f"Pipeline execution raised an exception: {e}")


class TestTransformCrsVertical(unittest.TestCase):
    """Regression tests for transform_crs Z handling"""

    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.megaplot = None
        megaplot_paths = [
            "../inst/extdata/Megaplot.las",
            "../../inst/extdata/Megaplot.las",
            "../../../inst/extdata/Megaplot.las",
        ]
        for path in megaplot_paths:
            full_path = os.path.join(os.path.dirname(__file__), path)
            if os.path.exists(full_path):
                self.megaplot = full_path
                break
        if self.megaplot is None:
            self.skipTest("Megaplot.las not found")

        self.temp_dir = tempfile.mkdtemp()

    def tearDown(self):
        if hasattr(self, "temp_dir") and os.path.exists(self.temp_dir):
            shutil.rmtree(self.temp_dir)

    def test_wkt_shorthand_target_is_stored_as_canonical_wkt(self):
        # set_crs()/transform_crs() accept GDAL shorthand such as "EPSG:26917+5703" via
        # SetFromUserInput(). Storing that literal string as the CRS's own WKT (instead of
        # exporting the parsed spatial reference back to WKT) corrupts write_las(): the literal
        # shorthand ends up in the WKT VLR, which strict WKT readers reject.
        baked = os.path.join(self.temp_dir, "baked.las")
        p0 = pylasr.Pipeline() + pylasr.set_crs("EPSG:26917+5703") + pylasr.write_las(baked)
        pylasr.execute(p0, self.megaplot)

        pipeline = pylasr.Pipeline() + pylasr.transform_crs("EPSG:32617+5703") + pylasr.summarise()
        result = pylasr.execute(pipeline, baked)
        wkt = result["data"][0]["summary"]["crs"]["wkt"]

        self.assertNotEqual(wkt.strip(), "EPSG:32617+5703")
        self.assertIn("COMPOUNDCRS", wkt)

    def test_two_ellipsoidal_crs_reproject_without_being_treated_as_equal(self):
        # vertical_id() used to give every uncoded ellipsoidal (3-axis) CRS the same id, -1, so
        # two different ones (e.g. WGS84 and NAD83(2011)) compared equal and the stage kept the
        # source Z untouched while still relabelling the output with the target's vertical CRS.
        baked = os.path.join(self.temp_dir, "baked_4979.las")
        p0 = pylasr.Pipeline() + pylasr.set_crs(4979) + pylasr.write_las(baked)
        pylasr.execute(p0, self.megaplot)

        out = os.path.join(self.temp_dir, "out_6319.las")
        pipeline = pylasr.Pipeline() + pylasr.transform_crs(6319) + pylasr.write_las(out)
        pylasr.execute(pipeline, baked)

        summary_pipeline = pylasr.Pipeline() + pylasr.summarise()
        result = pylasr.execute(summary_pipeline, out)
        self.assertEqual(result["data"][0]["summary"]["crs"]["epsg"], 6319)


class TestKeepLatest(unittest.TestCase):
    """Regression test for keep_latest's GPS week-time warning"""

    @pytest.fixture(autouse=True)
    def _inject_capfd(self, capfd):
        # warning()/print() write straight to the C fd, bypassing sys.stderr, so only an
        # fd-level capture (pytest's own, not contextlib.redirect_stderr) sees them
        self.capfd = capfd

    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.megaplot = None
        megaplot_paths = [
            "../inst/extdata/Megaplot.las",
            "../../inst/extdata/Megaplot.las",
            "../../../inst/extdata/Megaplot.las",
        ]
        for path in megaplot_paths:
            full_path = os.path.join(os.path.dirname(__file__), path)
            if os.path.exists(full_path):
                self.megaplot = full_path
                break
        if self.megaplot is None:
            self.skipTest("Megaplot.las not found")

    def test_warns_on_week_time_gpstime(self):
        # Megaplot.las stores GPS week time (global encoding bit 0 unset), which wraps every
        # week and does not order two acquisitions from different weeks
        pipeline = pylasr.reader_coverage() + pylasr.keep_latest(res=2.0, window=10.0)
        self.capfd.readouterr()
        pylasr.execute(pipeline, self.megaplot)
        self.assertIn("GPS week time", self.capfd.readouterr().err)

    def test_no_week_time_warning_for_another_attribute(self):
        pipeline = pylasr.reader_coverage() + pylasr.keep_latest(res=2.0, window=10.0, use_attribute="Intensity")
        self.capfd.readouterr()
        pylasr.execute(pipeline, self.megaplot)
        self.assertNotIn("GPS week time", self.capfd.readouterr().err)


class TestErrorHandling(unittest.TestCase):
    """Test error handling and edge cases"""

    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.temp_dir = tempfile.mkdtemp()

    def tearDown(self):
        if hasattr(self, "temp_dir") and os.path.exists(self.temp_dir):
            shutil.rmtree(self.temp_dir)

    def test_invalid_stage_parameters(self):
        """Test handling of invalid stage parameters"""
        # Test with invalid parameter types
        with self.assertRaises((TypeError, ValueError)):
            # Try to create a pipeline with invalid parameters
            pylasr.classify_with_sor(k="invalid", m="invalid")


EPT = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))), "inst", "extdata", "ept-test-multi", "ept.json")


def _npoints(result):
    return sum(e["summary"]["npoints"] for e in result["data"] if "summary" in e)


class TestMultipleEptEndpoints(unittest.TestCase):
    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.temp_dir = tempfile.mkdtemp()

    def tearDown(self):
        if hasattr(self, "temp_dir") and os.path.exists(self.temp_dir):
            shutil.rmtree(self.temp_dir)

    def test_two_endpoints_read_both(self):
        one = _npoints(pylasr.execute(
            pylasr.reader_coverage() + pylasr.summarise(), EPT))
        two = _npoints(pylasr.execute(
            pylasr.reader_coverage() + pylasr.summarise(), [EPT, EPT]))
        # 7 of the tiles' 73403 points fall outside boundsConforming and are skipped as buffer points
        self.assertEqual(one, 73396)
        self.assertEqual(two, 2 * one)

    def test_thirty_endpoints_read_them_all(self):
        """Thirty sources over the same ground: every one is read, and they merge in one chunk"""
        one = _npoints(pylasr.execute(
            pylasr.reader_coverage() + pylasr.summarise(), EPT))
        many = _npoints(pylasr.execute(
            pylasr.reader_coverage() + pylasr.summarise(), [EPT] * 30))
        self.assertEqual(many, 30 * one)

    def test_two_endpoints_under_a_query(self):
        one = _npoints(pylasr.execute(
            pylasr.reader_rectangles([273360.0], [5274360.0], [273490.0], [5274490.0])
            + pylasr.summarise(), EPT))
        two = _npoints(pylasr.execute(
            pylasr.reader_rectangles([273360.0], [5274360.0], [273490.0], [5274490.0])
            + pylasr.summarise(), [EPT, EPT]))
        self.assertEqual(one, 16294)
        self.assertEqual(two, 2 * one)

    def test_intersection_keeps_attributes_common_to_all_sources(self):
        query = pylasr.reader_rectangles([273360.0], [5274360.0], [273490.0], [5274490.0])
        one = os.path.join(self.temp_dir, "one.las")
        two = os.path.join(self.temp_dir, "two.las")
        pylasr.execute(query + pylasr.write_las(one), EPT)
        pylasr.execute(query + pylasr.write_las(two), [EPT, EPT])

        with open(one, "rb") as f:
            raw_one = f.read()
        with open(two, "rb") as f:
            raw_two = f.read()

        pdrf = raw_two[104]
        # gpstime is in the fixture's schema, so the intersection of two identical
        # sources must keep it: write_las picks a PDRF that carries gpstime
        self.assertIn(pdrf, (6, 7, 8, 10))

        n_one = struct.unpack_from("<Q", raw_one, 247)[0]
        n_two = struct.unpack_from("<Q", raw_two, 247)[0]
        self.assertEqual(n_two, 2 * n_one)


    def _las_from_ept(self):
        # a LAS written from the EPT inherits its scale and offset, so the two agree
        las = os.path.join(self.temp_dir, "from_ept.las")
        pylasr.execute(pylasr.reader_coverage() + pylasr.write_las(las), EPT)
        return las

    def test_las_and_ept_in_one_collection(self):
        las = self._las_from_ept()
        # EPT and las cover the same extent, so file by file each is a neighbour of the
        # other's chunk (as any two overlapping LAS files already are) and both get read
        # twice: once as its own chunk's main file, once as the other chunk's neighbour
        from_ept = _npoints(pylasr.execute(pylasr.reader_coverage() + pylasr.summarise(), EPT))
        from_las = _npoints(pylasr.execute(pylasr.reader_coverage() + pylasr.summarise(), las))
        both = _npoints(pylasr.execute(pylasr.reader_coverage() + pylasr.summarise(), [EPT, las]))
        self.assertEqual(both, 2 * (from_ept + from_las))

    def test_las_and_ept_merge_in_one_chunk(self):
        las = self._las_from_ept()
        query = pylasr.reader_rectangles([273360.0], [5274360.0], [273490.0], [5274490.0])
        one = _npoints(pylasr.execute(query + pylasr.summarise(), EPT))
        two = _npoints(pylasr.execute(query + pylasr.summarise(), [EPT, las]))
        self.assertEqual(two, 2 * one)

    def test_source_order_does_not_matter(self):
        las = self._las_from_ept()
        query = pylasr.reader_rectangles([273360.0], [5274360.0], [273490.0], [5274490.0])
        a = _npoints(pylasr.execute(query + pylasr.summarise(), [EPT, las]))
        b = _npoints(pylasr.execute(query + pylasr.summarise(), [las, EPT]))
        self.assertEqual(a, b)

    def test_a_buffered_stage_does_not_index_the_ept(self):
        # a stage asking for a buffer pulls in the lax writer, which must skip the endpoint
        las = self._las_from_ept()
        query = pylasr.reader_rectangles([273360.0], [5274360.0], [273490.0], [5274490.0])
        pipeline = query + pylasr.sampling_pixel(res=2.0) + pylasr.summarise()
        self.assertGreater(_npoints(pylasr.execute(pipeline, [EPT, las])), 0)

    def _xyz(self, files):
        out = os.path.join(self.temp_dir, "out.las")
        query = pylasr.reader_rectangles([273360.0], [5274360.0], [273490.0], [5274490.0])
        pylasr.execute(query + pylasr.write_las(out), files)
        with open(out, "rb") as f:
            raw = f.read()
        start, = struct.unpack_from("<I", raw, 96)
        size, = struct.unpack_from("<H", raw, 105)
        scale = struct.unpack_from("<3d", raw, 131)
        offset = struct.unpack_from("<3d", raw, 155)
        points = []
        for i in range(start, len(raw), size):
            xyz = struct.unpack_from("<3i", raw, i)
            points.append(tuple(round(v * s + o, 5) for v, s, o in zip(xyz, scale, offset)))
        return points

    def test_sources_with_different_scale_merge(self):
        # Topography.las is quantized at 0.00025 with an offset, the EPT tiles at 0.01 without
        topography = os.path.normpath(os.path.join(os.path.dirname(EPT), "..", "Topography.las"))
        merged = self._xyz([EPT, topography])
        expected = self._xyz(EPT) + self._xyz(topography)
        self.assertEqual(len(merged), len(expected))
        self.assertEqual(set(merged) ^ set(expected), set())

    def test_write_lax_skips_ept_endpoints_called_directly(self):
        # write_lax(), called directly rather than auto-inserted for a buffered stage,
        # always runs the eager process(FileCollection*&) path (onthefly=false) and used
        # to LAS-open every entry including an ept.json, failing with a LASlib internal error
        las = self._las_from_ept()
        result = pylasr.execute(pylasr.write_lax(), [EPT, las])
        self.assertTrue(result["success"])

    def test_reader_coverage_merges_a_buffered_neighbour_of_either_kind(self):
        # File-by-file chunking (reader_coverage, not a query) makes each file its own
        # chunk's main source and puts any other file overlapping its buffered extent in
        # neighbour_files -- EPT included, and regardless of whether the chunk's own main
        # file is LAS or EPT. A buffer-requiring stage must still read those neighbours.
        las = self._las_from_ept()
        from_ept = _npoints(pylasr.execute(pylasr.reader_coverage() + pylasr.summarise(), EPT))
        from_las = _npoints(pylasr.execute(pylasr.reader_coverage() + pylasr.summarise(), las))

        pipeline = pylasr.reader_coverage() + pylasr.classify_with_sor(k=8, m=6) + pylasr.summarise()
        result = pylasr.execute(pipeline, [EPT, las])
        # Two chunks (main=EPT, main=las), each must also read the other file as a
        # buffer-only neighbour: the total is twice the sum of the two files read alone
        self.assertEqual(_npoints(result), 2 * (from_ept + from_las))


TOPOGRAPHY = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))), "inst", "extdata", "Topography.las")


def _summary(result):
    return next(e["summary"] for e in result["data"] if "summary" in e)


class TestEquivalentCrs(unittest.TestCase):
    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.temp_dir = tempfile.mkdtemp()

    def tearDown(self):
        if hasattr(self, "temp_dir") and os.path.exists(self.temp_dir):
            shutil.rmtree(self.temp_dir)

    def test_same_crs_written_in_another_wkt(self):
        probe = pylasr.reader_rectangles([0.0], [0.0], [1.0], [1.0]) + pylasr.summarise()
        wkt = _summary(pylasr.execute(probe, TOPOGRAPHY))["crs"]["wkt"]
        # renaming the axes changes the text, not the CRS
        other = wkt.replace('"easting (E(X))"', '"X"').replace('"northing (N(Y))"', '"Y"')
        self.assertNotEqual(other, wkt)

        copy = os.path.join(self.temp_dir, "copy.las")
        pylasr.execute(pylasr.reader_coverage() + pylasr.set_crs(other) + pylasr.write_las(copy), TOPOGRAPHY)

        query = pylasr.reader_rectangles([273360.0], [5274360.0], [273490.0], [5274490.0])
        one = _summary(pylasr.execute(query + pylasr.summarise(), TOPOGRAPHY))["npoints"]
        both = _summary(pylasr.execute(query + pylasr.summarise(), [TOPOGRAPHY, copy]))["npoints"]
        self.assertEqual(both, 2 * one)


class TestChunkCrsPropagation(unittest.TestCase):
    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.temp_dir = tempfile.mkdtemp()

    def tearDown(self):
        if hasattr(self, "temp_dir") and os.path.exists(self.temp_dir):
            shutil.rmtree(self.temp_dir)

    def _npoints_near_native_extent(self, path):
        # A hair inside Topography.las's native (EPSG:2949) extent, so a source CRS lost to
        # a stale chunk.crs (points left in degrees, or shifted to another projection) misses it
        query = pylasr.reader_rectangles([273357.2], [5274357.2], [273642.8], [5274642.8]) + pylasr.summarise()
        return _summary(pylasr.execute(query, path))["npoints"]

    def test_chained_transform_crs_returns_to_the_source_crs(self):
        out = os.path.join(self.temp_dir, "roundtrip.las")
        pipeline = pylasr.transform_crs(4326) + pylasr.transform_crs(2949) + pylasr.write_las(out)
        pylasr.execute(pipeline, TOPOGRAPHY)

        baseline = self._npoints_near_native_extent(TOPOGRAPHY)
        roundtrip = self._npoints_near_native_extent(out)
        self.assertGreater(roundtrip, 0.9 * baseline)

    def test_set_crs_then_transform_crs_to_the_same_crs_is_identity(self):
        # Declares a CRS other than the file's own, so chunk.crs (the file's native CRS) and
        # the declared one disagree; source_crs must follow the declaration, not the file
        other_epsg = 32619
        out = os.path.join(self.temp_dir, "identity.las")
        pipeline = pylasr.set_crs(other_epsg) + pylasr.transform_crs(other_epsg) + pylasr.write_las(out)
        pylasr.execute(pipeline, TOPOGRAPHY)

        baseline = self._npoints_near_native_extent(TOPOGRAPHY)
        after = self._npoints_near_native_extent(out)
        self.assertEqual(after, baseline)

    def test_triangulation_built_before_transform_crs_is_refused(self):
        # The mesh keeps the coordinates of the source CRS, where the reprojected points no longer are
        mesh = pylasr.triangulate(filter=["Classification == 2"])
        dtm = os.path.join(self.temp_dir, "dtm.tif")
        pipeline = mesh + pylasr.transform_crs(32619) + pylasr.rasterize_triangulation(mesh, 10.0, dtm)
        with self.assertRaisesRegex(Exception, "built before transform_crs"):
            pylasr.execute(pipeline, TOPOGRAPHY)

        # Triangulating after the reprojection gives a surface in the target CRS
        pipeline = pylasr.transform_crs(32619) + mesh + pylasr.rasterize_triangulation(mesh, 10.0, dtm)
        pylasr.execute(pipeline, TOPOGRAPHY)
        cells = read_raster_cells(dtm)
        self.assertGreater(len(cells), 0)
        self.assertGreater(min(x for x, _, _ in cells), 355000)


class TestQueryAcrossCollectionCrs(unittest.TestCase):
    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.temp_dir = tempfile.mkdtemp()

        xmid = (273357.14 + 273642.86) / 2
        self.left = os.path.join(self.temp_dir, "left.las")
        self.right = os.path.join(self.temp_dir, "right_4326.las")

        pylasr.execute(
            pylasr.reader_rectangles([273357.14], [5274357.14], [xmid], [5274642.85]) + pylasr.write_las(self.left),
            TOPOGRAPHY,
        )
        pylasr.execute(
            pylasr.reader_rectangles([xmid], [5274357.14], [273642.86], [5274642.85])
            + pylasr.transform_crs(4326)
            + pylasr.write_las(self.right),
            TOPOGRAPHY,
        )

    def tearDown(self):
        if hasattr(self, "temp_dir") and os.path.exists(self.temp_dir):
            shutil.rmtree(self.temp_dir)

    def test_query_matching_only_a_differently_projected_file_is_refused(self):
        # The spatial index is in the collection's (left file's) CRS. A query landing only in
        # the right, EPSG:4326 tile must not be read with catalog-CRS bounds against it
        query = pylasr.reader_rectangles([273550.0], [5274400.0], [273642.86], [5274600.0]) + pylasr.summarise()
        with self.assertRaises(Exception):
            pylasr.execute(query, [self.left, self.right])

    def test_query_matching_only_the_collection_crs_file_still_works(self):
        query = pylasr.reader_rectangles([273357.14], [5274357.14], [273450.0], [5274500.0]) + pylasr.summarise()
        result = _summary(pylasr.execute(query, [self.left, self.right]))
        self.assertGreater(result["npoints"], 0)


def _cone_las(path, apex_x, apex_y, apex_h):
    """A single-apex conical canopy, wide enough to exercise a real max_cr and chunk size"""
    x, y, z = [], [], []
    for xi in range(int(apex_x) - 75, int(apex_x) + 76):
        for yi in range(int(apex_y) - 75, int(apex_y) + 76):
            d = ((xi - apex_x) ** 2 + (yi - apex_y) ** 2) ** 0.5
            x.append(float(xi))
            y.append(float(yi))
            z.append(max(0.5, apex_h - d))
    write_las(path, x, y, z)


class TestRandomWalker(unittest.TestCase):
    """Regression tests for random_walker's buffer size and crown radius bugs"""

    APEX = (135.5, 125.5, 30.0)

    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.temp_dir = tempfile.mkdtemp()
        self.las = os.path.join(self.temp_dir, "cone.las")
        _cone_las(self.las, *self.APEX)

    def tearDown(self):
        if hasattr(self, "temp_dir") and os.path.exists(self.temp_dir):
            shutil.rmtree(self.temp_dir)

    def _run(self, max_cr, chunk=None):
        tif = os.path.join(self.temp_dir, f"out_{chunk}.tif")
        chm = pylasr.rasterize(1.0, 1.0, ["max"])
        seed = pylasr.local_maximum_raster(chm, 5, min_height=2.0)
        tree = pylasr.random_walker(chm, seed, max_cr=max_cr, ofile=tif)
        pipeline = chm + seed + tree
        if chunk:
            pipeline.set_chunk(chunk)
        result = pylasr.execute(pipeline, [self.las])
        self.assertTrue(result["success"], result.get("message"))
        return read_raster_cells(tif)

    def test_buffer_derives_from_max_cr(self):
        """A chunk boundary must not lose cells a seed just beyond it should still own"""
        unchunked = self._run(max_cr=40.0)
        chunked = self._run(max_cr=40.0, chunk=50.0)
        self.assertEqual(len(chunked), len(unchunked))

    def test_crown_radius_enforced(self):
        """No labeled cell may lie beyond max_cr/2 of the seed that claims it"""
        max_cr = 10.0
        apex_x, apex_y, _ = self.APEX
        cells = self._run(max_cr=max_cr)

        self.assertGreater(len(cells), 0)
        for x, y, _ in cells:
            dist = ((x - apex_x) ** 2 + (y - apex_y) ** 2) ** 0.5
            # +1 cell for the seed-to-cell-center snap, not the sqrt(2) a square window allowed
            self.assertLessEqual(dist, max_cr / 2 + 1.0)

    def test_max_cr_must_be_positive(self):
        """A non-positive max_cr must be rejected, not walk the solver off the raster"""
        chm = pylasr.rasterize(1.0, 1.0, ["max"])
        seed = pylasr.local_maximum_raster(chm, 5, min_height=2.0)
        tree = pylasr.random_walker(chm, seed, max_cr=-5.0)
        pipeline = chm + seed + tree

        with self.assertRaises(ValueError):
            pylasr.execute(pipeline, [self.las])


class TestMultichm(unittest.TestCase):
    """Regression tests for the multichm buffer size and tie-handling bugs"""

    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.temp_dir = tempfile.mkdtemp()

    def tearDown(self):
        if hasattr(self, "temp_dir") and os.path.exists(self.temp_dir):
            shutil.rmtree(self.temp_dir)

    def test_buffer_covers_dist_2d(self):
        """A candidate near a chunk boundary must still see a taller tree suppressing it
        across dist_2d, even though dist_2d exceeds both ws and dist_3d"""
        las = os.path.join(self.temp_dir, "buffer.las")
        write_las(
            las,
            [106.5, 112.5, 100.0, 120.0],
            [105.5, 105.5, 100.0, 110.0],
            [20.0, 10.0, 0.0, 0.0],
        )

        def run(chunk=None):
            ofile = os.path.join(self.temp_dir, f"out_{chunk}.gpkg")
            pipeline = pylasr.multichm(
                res=1.0, ws=1.0, min_height=2.0, dist_2d=8.0, dist_3d=1.0, ofile=ofile
            )
            if chunk:
                pipeline.set_chunk(chunk)
            result = pylasr.execute(pipeline, [las])
            self.assertTrue(result["success"], result.get("message"))
            return read_points(ofile)

        self.assertEqual(len(run()), 1)
        self.assertEqual(len(run(chunk=10.0)), 1)

    def test_a_chunk_without_first_returns_is_not_closed(self):
        """A chunk holding no first return has no cover: the stand is open, not an error"""
        las = os.path.join(self.temp_dir, "nofirst.las")
        write_las(
            las,
            [100.5, 101.5, 101.5, 101.5, 100.5, 101.5],
            [100.5, 100.5, 100.5, 100.5, 104.5, 104.5],
            [20.0, 4.0, 5.0, 6.0, 0.0, 0.0],
            return_number=2,
            number_of_returns=2,
        )

        ofile = os.path.join(self.temp_dir, "out_nofirst.gpkg")
        pipeline = pylasr.multichm(
            res=1.0, ws=3.0, dist_2d=0.5, dist_3d=0.5, ofile=ofile,
            cover_min=0.6, depth_max=4.0,
        )
        result = pylasr.execute(pipeline, [las])
        self.assertTrue(result["success"], result.get("message"))

        # with no cover to test the depth rule stays out of the way, as in a stand that is open
        self.assertEqual(sorted(round(p[2], 2) for p in read_points(ofile)), [4.95, 20.0])

    def test_tie_handling_matches_reference(self):
        """On a flat run of equal-height cells, ties must resolve the way
        lidRplugins::multichm() does and not collapse to a single survivor"""
        las = os.path.join(self.temp_dir, "tie.las")
        x = [100.5 + i for i in range(13)] + [99.0, 115.0]
        y = [100.5] * 13 + [99.0, 102.0]
        z = [10.0] * 13 + [0.0, 0.0]
        write_las(las, x, y, z)

        ofile = os.path.join(self.temp_dir, "out_tie.gpkg")
        pipeline = pylasr.multichm(res=1.0, ws=3.0, ofile=ofile)
        result = pylasr.execute(pipeline, [las])
        self.assertTrue(result["success"], result.get("message"))

        points = sorted(read_points(ofile))
        self.assertEqual([round(p[0], 1) for p in points], [100.5, 106.5, 112.5])

    def test_variable_window(self):
        """The window follows the height: a short tree 3 m from a tall one survives, a tall
        one 4 m from it does not. Neither fixed window gives that"""
        las = os.path.join(self.temp_dir, "vwf.las")
        write_las(las, [100.5, 103.5, 96.5, 90.0, 110.0], [100.5] * 3 + [90.0, 110.0], [20.0, 8.0, 19.0, 0.0, 0.0])

        def run(name, **window):
            ofile = os.path.join(self.temp_dir, f"out_{name}.gpkg")
            pipeline = pylasr.multichm(res=1.0, min_height=2.0, dist_2d=1.0, dist_3d=1.0, ofile=ofile, **window)
            result = pylasr.execute(pipeline, [las])
            self.assertTrue(result["success"], result.get("message"))
            return sorted(round(p[0], 1) for p in read_points(ofile))

        lut = [5.0] * 11 + [5.0 + 0.4 * i for i in range(1, 11)]
        self.assertEqual(run("lut", ws=0.0, ws_lut=lut, ws_lut_step=1.0), [100.5, 103.5])
        self.assertEqual(run("small", ws=5.0), [96.5, 100.5, 103.5])
        self.assertEqual(run("large", ws=9.0), [100.5])


class TestMultichmDepth(unittest.TestCase):
    """The depth gate of multichm: height floors, depth under the canopy, spacing and zrep.

    The fixture is a surface tree over one cell that holds an understory peak at 4 to 6 m plus
    ground returns. The peak is a candidate of the second layer, 1 m from the surface tree, so its
    depth is the height of that tree minus its own: 15.05 m under a 20 m crown, 3.05 m under an 8 m
    one. The stand is closed when the surface returns are at least 60% of the first returns.
    """

    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.temp_dir = tempfile.mkdtemp()

    def tearDown(self):
        if hasattr(self, "temp_dir") and os.path.exists(self.temp_dir):
            shutil.rmtree(self.temp_dir)

    def tops(self, name, crown=20.0, ground=1, **params):
        """Tops of one run as (x, z), the understory cell holding 4, 5 and 6 m returns"""
        las = os.path.join(self.temp_dir, name + ".las")
        x = [100.5, 101.5, 101.5, 101.5] + [100.5, 101.5] * ground
        y = [100.5] * 4 + [104.5, 104.5] * ground
        z = [crown, 4.0, 5.0, 6.0] + [0.0, 0.0] * ground
        write_las(las, x, y, z)

        ofile = os.path.join(self.temp_dir, name + ".gpkg")
        pipeline = pylasr.multichm(
            res=1.0, ws=3.0, dist_2d=0.5, dist_3d=0.5, ofile=ofile, **params
        )
        result = pylasr.execute(pipeline, [las])
        self.assertTrue(result["success"], result.get("message"))

        return sorted((round(px, 1), round(pz, 2)) for px, py, pz in read_points(ofile))

    def test_depth_keeps_only_the_shallow_peaks(self):
        """A closed stand drops a peak 15 m under its crown, and keeps it when the depth bound allows it"""
        self.assertEqual(self.tops("stock"), [(100.5, 20.0), (101.5, 4.95)])
        self.assertEqual(self.tops("d4", cover_min=0.6, depth_max=4.0), [(100.5, 20.0)])
        self.assertEqual(self.tops("d20", cover_min=0.6, depth_max=20.0),
                         [(100.5, 20.0), (101.5, 4.95)])

    def test_depth_rule_needs_a_closed_stand(self):
        """The depth bound reads the cover: an open stand keeps the peak and the distance filter"""
        self.assertEqual(self.tops("open", ground=5, depth_max=4.0),
                         [(100.5, 20.0), (101.5, 4.95)])

    def test_deeper_candidates_have_a_height_floor(self):
        """zmin discards the deeper layers below it, zmin_surface the surface ones"""
        self.assertEqual(self.tops("zmin", zmin=5.0), [(100.5, 20.0)])
        self.assertEqual(self.tops("zsurf", zmin_surface=25.0), [(101.5, 4.95)])

    def test_near_2d_binds_every_top_of_a_closed_stand(self):
        """In a closed stand near_2d replaces the distance filter for every top, surface included"""
        self.assertEqual(self.tops("n2", cover_min=0.6, near_2d=2.0), [(100.5, 20.0)])
        self.assertEqual(self.tops("n05", cover_min=0.6, near_2d=0.5),
                         [(100.5, 20.0), (101.5, 4.95)])

    def test_lit_union_keeps_a_lit_peak_under_the_depth_bound(self):
        """A peak lit from above and no deeper than 5 m survives a depth bound of 2 m"""
        self.assertEqual(self.tops("unlit", crown=8.0, cover_min=0.6, depth_max=2.0),
                         [(100.5, 8.0)])
        self.assertEqual(self.tops("lit", crown=8.0, cover_min=0.6, depth_max=2.0, lit_union=True),
                         [(100.5, 8.0), (101.5, 4.95)])

    def test_zrep_reports_the_contiguous_top(self):
        """zrep climbs the returns above the candidate's own top and stops at the 14 m gap"""
        self.assertEqual(self.tops("zrep", report="zrep"), [(100.5, 20.0), (101.5, 6.0)])


if __name__ == "__main__":
    unittest.main(verbosity=2)


class TestAreaOfInterest(unittest.TestCase):
    """Test the area of interest clipping the readers"""

    # Bounding box of Topography.las
    XMIN, YMIN, XMAX, YMAX = 273357, 5274357, 273643, 5274643
    XMID, YMID = 273500, 5274500

    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.las = None
        for path in [
            "../inst/extdata/Topography.las",
            "../../inst/extdata/Topography.las",
            "../../../inst/extdata/Topography.las",
        ]:
            full_path = os.path.join(os.path.dirname(__file__), path)
            if os.path.exists(full_path):
                self.las = full_path
                break

        if not self.las:
            self.skipTest("Topography LAS file not found")

    def npoints(self, aoi=None):
        reader = pylasr.reader_coverage() if aoi is None else pylasr.reader_polygons(aoi=aoi)
        pipeline = reader + pylasr.summarise()
        result = pipeline.execute([self.las])
        self.assertTrue(result["success"], "Pipeline execution failed")
        return result["data"][0]["summary"]["npoints"]

    @staticmethod
    def ring(xmin, ymin, xmax, ymax):
        return [[xmin, ymin], [xmax, ymin], [xmax, ymax], [xmin, ymax], [xmin, ymin]]

    @classmethod
    def box(cls, xmin, ymin, xmax, ymax):
        vertices = ", ".join(f"{x} {y}" for x, y in cls.ring(xmin, ymin, xmax, ymax))
        return f"POLYGON(({vertices}))"

    def test_aoi_covering_the_data_keeps_every_point(self):
        """An area of interest larger than the data changes nothing"""
        self.assertEqual(self.npoints(self.box(self.XMIN, self.YMIN, self.XMAX, self.YMAX)), self.npoints())

    def test_aoi_halves_partition_the_point_cloud(self):
        """Two halves of the coverage add up to the whole"""
        left = self.npoints(self.box(self.XMIN, self.YMIN, self.XMID, self.YMAX))
        right = self.npoints(self.box(self.XMID, self.YMIN, self.XMAX, self.YMAX))
        self.assertEqual(left + right, self.npoints())

    def test_aoi_from_coordinate_rings_matches_wkt(self):
        """Nested lists of coordinates describe the same area as the WKT"""
        wkt = self.npoints(self.box(self.XMIN, self.YMIN, self.XMID, self.YMAX))
        rings = self.npoints([self.ring(self.XMIN, self.YMIN, self.XMID, self.YMAX)])
        self.assertEqual(rings, wkt)

    def test_aoi_from_multipolygon_rings(self):
        """One more level of nesting describes a multipolygon"""
        halves = [
            [self.ring(self.XMIN, self.YMIN, self.XMID, self.YMAX)],
            [self.ring(self.XMID, self.YMIN, self.XMAX, self.YMAX)],
        ]
        self.assertEqual(self.npoints(halves), self.npoints())

    def test_aoi_hole_is_subtracted(self):
        """A hole removes exactly the points the hole alone would keep"""
        outer = self.ring(self.XMIN, self.YMIN, self.XMAX, self.YMAX)
        inner = self.ring(273450, 5274450, 273550, 5274550)
        holed = self.npoints([outer, inner])
        hole = self.npoints([inner])
        self.assertEqual(holed + hole, self.npoints())

    def test_aoi_chunking_does_not_change_the_points(self):
        """A chunk size tiles the area of interest instead of being refused"""
        aoi = self.box(self.XMIN, self.YMIN, self.XMID, self.YMAX)
        pipeline = pylasr.reader_polygons(aoi=aoi) + pylasr.summarise()
        pipeline.set_chunk(100)
        result = pipeline.execute([self.las])
        self.assertTrue(result["success"], "Pipeline execution failed")
        self.assertEqual(result["data"][0]["summary"]["npoints"], self.npoints(aoi))

    def test_auto_chunking_does_not_change_the_points(self):
        """Chunks sized on the memory they can afford keep every point of the area"""
        aoi = self.box(self.XMIN, self.YMIN, self.XMID, self.YMAX)
        pipeline = pylasr.reader_polygons(aoi=aoi) + pylasr.rasterize(res=0.05, window=0) + pylasr.summarise()
        result = pipeline.execute([self.las])
        self.assertTrue(result["success"], "Pipeline execution failed")
        self.assertEqual(result["data"][0]["summary"]["npoints"], self.npoints(aoi))

    def test_aoi_chunking_tiles_the_rasters(self):
        """The tiles of a chunked area of interest are written one by one"""
        aoi = self.box(self.XMIN, self.YMIN, self.XMID, self.YMAX)
        temp_dir = tempfile.mkdtemp()
        try:
            pipeline = pylasr.reader_polygons(aoi=aoi) + pylasr.rasterize(
                res=2, window=2, ofile=os.path.join(temp_dir, "*_chm.tif")
            )
            pipeline.set_chunk(100)
            self.assertTrue(pipeline.execute([self.las])["success"], "Pipeline execution failed")
            self.assertGreater(len(glob.glob(os.path.join(temp_dir, "*.tif"))), 1)
        finally:
            shutil.rmtree(temp_dir)

    def test_aoi_outside_the_data_returns_nothing(self):
        """An area of interest that reaches no file is not an error"""
        self.assertEqual(self.npoints(self.box(280000, 5280000, 280100, 5280100)), 0)

    def test_invalid_aoi_is_rejected(self):
        """A malformed or non areal geometry is refused with a readable message"""
        with self.assertRaises(Exception):
            self.npoints("POLYGON((0 0, 1 1")
        with self.assertRaises(Exception):
            self.npoints("POINT(0 0)")

    def test_aoi_clips_ept_like_las(self):
        """An EPT endpoint is clipped exactly like the LAS holding the same points"""
        ept = None
        for path in [
            "../inst/extdata/ept-test-multi/ept.json",
            "../../inst/extdata/ept-test-multi/ept.json",
            "../../../inst/extdata/ept-test-multi/ept.json",
        ]:
            full_path = os.path.join(os.path.dirname(__file__), path)
            if os.path.exists(full_path):
                ept = full_path
                break

        if not ept:
            self.skipTest("EPT test endpoint not found")

        concave = (
            "POLYGON((273357 5274357, 273500 5274357, 273500 5274500, 273643 5274500, "
            "273643 5274643, 273357 5274643, 273357 5274357))"
        )

        temp_dir = tempfile.mkdtemp()
        try:
            counts = []
            for name, source in [("ept", ept), ("las", self.las)]:
                written = os.path.join(temp_dir, f"aoi_{name}.las")
                pipeline = pylasr.reader_polygons(aoi=concave) + pylasr.write_las(ofile=written)
                self.assertTrue(pipeline.execute([source])["success"], "Pipeline execution failed")

                pipeline = pylasr.reader_coverage() + pylasr.summarise()
                counts.append(pipeline.execute([written])["data"][0]["summary"]["npoints"])

            self.assertEqual(counts[0], counts[1])
        finally:
            shutil.rmtree(temp_dir)

    def test_island_in_a_hole_is_not_double_counted(self):
        """The island's box sits entirely inside the donut's box: a point there must be read once"""
        outer = self.ring(self.XMIN, self.YMIN, self.XMAX, self.YMAX)
        hole = self.ring(273437, 5274437, 273563, 5274563)
        island = self.ring(273477, 5274477, 273523, 5274523)

        donut_alone = self.npoints([outer, hole])
        island_alone = self.npoints([island])
        combined = self.npoints([[outer, hole], [island]])

        self.assertEqual(combined, donut_alone + island_alone)

    def test_island_in_a_hole_is_not_double_counted_when_chunked(self):
        """The same disjoint-box check, but tiled: overlapping boxes tile into overlapping chunks too"""
        outer = self.ring(self.XMIN, self.YMIN, self.XMAX, self.YMAX)
        hole = self.ring(273437, 5274437, 273563, 5274563)
        island = self.ring(273477, 5274477, 273523, 5274523)

        donut_alone = self.npoints([outer, hole])
        island_alone = self.npoints([island])

        pipeline = pylasr.reader_polygons(aoi=[[outer, hole], [island]]) + pylasr.summarise()
        pipeline.set_chunk(50)
        result = pipeline.execute([self.las])
        self.assertTrue(result["success"], "Pipeline execution failed")

        self.assertEqual(result["data"][0]["summary"]["npoints"], donut_alone + island_alone)
