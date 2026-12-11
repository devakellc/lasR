"""Execution plans inspect metadata without executing or mutating pipelines."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

try:
    import pylasr
except ImportError:
    pylasr = None


@unittest.skipIf(pylasr is None, "pylasr not available")
class TestPipelinePlan(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="lasr-plan-")
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.fixture = Path(__file__).resolve().parents[2] / "inst/extdata/Example.las"
        self.assertTrue(self.fixture.is_file(), "bundled LAS fixture is required")
        self.input_file = str(self.fixture)

    @staticmethod
    def diagnostics(report, code=None, severity=None):
        return [item for item in report["diagnostics"]
                if (code is None or item["code"] == code)
                and (severity is None or item["severity"] == severity)]

    def assert_error(self, report, code):
        self.assertEqual(report["status"], "invalid")
        self.assertIs(report["valid"], False)
        self.assertTrue(self.diagnostics(report, code, "error"), report)

    def serialized(self, pipeline, filename):
        path = self.root / filename
        pipeline.write_json(str(path))
        configuration = json.loads(path.read_text())
        # JSON export inserts temporary catalog/reader stages with fresh UIDs.
        # Their configuration must stay unchanged, not their temporary IDs.
        for stage in configuration["pipeline"]:
            if stage["algoname"] in ("build_catalog", "reader"):
                stage.pop("uid", None)
        return configuration

    def test_report_contract_and_validation_alias(self):
        pipeline = pylasr.summarise(metrics=["z_max", "i_mean", "count"])
        pipeline.set_sequential_strategy()
        report = pipeline.plan(self.input_file)
        self.assertEqual(report["schema_version"], 1)
        self.assertEqual(report["status"], "valid")
        self.assertIs(report["valid"], True)
        self.assertEqual(report["scope"], "inputs")
        for key in ("inputs", "stages", "outputs", "chunks", "diagnostics"):
            self.assertIsInstance(report[key], list)
        self.assertEqual(len(report["chunks"]), 1)
        self.assertEqual(report["chunks"][0]["id"], 0)
        for key in ("requested", "effective"):
            self.assertTrue({"buffer", "chunk", "strategy", "ncores",
                             "concurrent_files", "concurrent_points"}
                            <= set(report["processing"][key]))
        self.assertEqual(report, pipeline.validate(self.input_file))
        json.dumps(report, allow_nan=False)

    def test_missing_inputs_are_incomplete(self):
        pipeline = pylasr.summarise(metrics=["z_max"])
        report = pipeline.plan()
        self.assertEqual(report["status"], "incomplete")
        self.assertIsNone(report["valid"])
        self.assertIsNone(report["chunks"])
        self.assertEqual(report["scope"], "pipeline")
        self.assertTrue(self.diagnostics(report, "missing_inputs", "deferred"))

    def test_pathlike_and_iterable_inputs_share_execution_conventions(self):
        pipeline = pylasr.summarise(metrics=["z_max"])
        expected = pipeline.plan(self.input_file)
        self.assertEqual(pipeline.plan(self.fixture), expected)
        self.assertEqual(pipeline.plan([self.fixture]), expected)
        self.assertEqual(pipeline.plan((path for path in [self.fixture])), expected)
        self.assertEqual(pipeline.validate((self.fixture,)), expected)

        class BytesPath:
            def __fspath__(self):
                return b"not-a-text-path.las"

        for invalid in ([123], [self.fixture, 123], BytesPath(), b"points.las"):
            with self.subTest(invalid=invalid):
                with self.assertRaises((TypeError, ValueError)):
                    pipeline.plan(invalid)

    def test_plans_do_not_change_configured_inputs_or_processing_options(self):
        pipeline = pylasr.summarise(metrics=["z_max"])
        pipeline.set_files([str(self.fixture)])
        pipeline.set_concurrent_files_strategy(2)
        pipeline.set_buffer(0)
        original_pipeline = pipeline.to_string()
        before = self.serialized(pipeline, "before.json")
        original = pipeline.plan()
        other = self.root / "other.las"
        shutil.copyfile(self.fixture, other)
        override = pipeline.plan([str(other)])
        self.assertNotEqual(original["inputs"], override["inputs"])
        self.assertEqual(original, pipeline.plan())
        self.assertEqual(before, self.serialized(pipeline, "after.json"))
        self.assertEqual(pipeline.to_string(), original_pipeline)

    def test_missing_metrics_filters_and_edit_attributes(self):
        pipelines = [pylasr.summarise(metrics=["HAG_mean"]),
                     pylasr.delete_points(["HAG > 0"]),
                     pylasr.edit_attribute(attribute="HAG", value=1)]
        for pipeline in pipelines:
            with self.subTest(pipeline=pipeline.to_string()):
                report = pipeline.validate(self.input_file)
                self.assert_error(report, "missing_attribute")
                self.assertTrue(any(item.get("attribute") == "HAG"
                                    for item in self.diagnostics(report, "missing_attribute")))

    def test_added_and_removed_attributes_follow_stage_order(self):
        add = pylasr.add_attribute("double", "HAG", "Height above ground")
        use = pylasr.edit_attribute(attribute="HAG", value=7) + pylasr.summarise(metrics=["HAG_mean"])
        self.assertIs((add + use).plan(self.input_file)["valid"], True)
        self.assert_error((use + add).plan(self.input_file), "missing_attribute")
        self.assert_error((add + pylasr.remove_attribute("HAG") + use).plan(self.input_file),
                          "missing_attribute")

    def test_buffer_adjustment_and_pcd_incompatibility(self):
        pipeline = pylasr.triangulate() + pylasr.write_las(str(self.root / "*.las"))
        pipeline.set_buffer(0)
        report = pipeline.plan(self.input_file)
        self.assertIs(report["valid"], True)
        self.assertEqual(report["processing"]["requested"]["buffer"], 0)
        self.assertEqual(report["processing"]["effective"]["buffer"], 20)
        self.assertEqual(report["chunks"][0]["buffer"], 20)
        invalid = pylasr.triangulate() + pylasr.write_pcd(str(self.root / "*.pcd"))
        self.assert_error(invalid.plan(self.input_file), "pcd_buffer")
        self.assertEqual(list(self.root.iterdir()), [])

    def test_writer_planning_does_not_create_or_truncate_files(self):
        existing = self.root / "existing.tif"
        existing.write_bytes(b"preserve this file")
        output = self.root / "result_*.las"
        pipeline = (pylasr.rasterize(1, 1, ["max"], ofile=str(existing))
                    + pylasr.write_las(str(output)))
        report = pipeline.plan(self.input_file)
        self.assertIs(report["valid"], True)
        self.assertTrue(self.diagnostics(report, "output_exists", "warning"))
        self.assertEqual(existing.read_bytes(), b"preserve this file")
        self.assertEqual(os.listdir(self.root), ["existing.tif"])

    def test_callbacks_are_not_executed(self):
        called = []

        def callback(points):
            called.append(True)
            raise AssertionError("planning must not invoke callbacks")

        pipeline = pylasr.callback(callback, expose="xyz") + pylasr.summarise()
        report = pipeline.plan(self.input_file)
        self.assertEqual(called, [])
        self.assertEqual(report["status"], "incomplete")
        self.assertIsNone(report["valid"])
        self.assertTrue(self.diagnostics(report, severity="deferred"))

    def test_normalized_collisions_and_input_overwrites_are_errors(self):
        target = str(self.root / "shared.las")
        alias = os.path.join(str(self.root), ".", "shared.las")
        pipeline = pylasr.write_las(target) + pylasr.write_las(alias)
        self.assert_error(pipeline.plan(self.input_file), "output_collision")
        before = self.fixture.read_bytes()
        self.assert_error(pylasr.write_las(str(self.fixture)).plan(self.input_file),
                          "output_overwrites_input")
        self.assertEqual(before, self.fixture.read_bytes())
        self.assertFalse(Path(target).exists())

    def test_duplicate_tile_names_and_merged_output(self):
        inputs = []
        for name in ("a", "b"):
            directory = self.root / name
            directory.mkdir()
            path = directory / "tile.las"
            shutil.copyfile(self.fixture, path)
            inputs.append(str(path))
        self.assert_error(pylasr.write_las(str(self.root / "*.las")).plan(inputs),
                          "output_collision")
        merged = pylasr.write_las(str(self.root / "merged.las")).plan(inputs)
        self.assertIs(merged["valid"], True)
        self.assertEqual(len(merged["chunks"]), 2)

    def test_bad_configuration_returns_invalid_report(self):
        for value in (-1, float("nan"), float("inf")):
            with self.subTest(buffer=value):
                pipeline = pylasr.summarise()
                pipeline.set_buffer(value)
                report = pipeline.plan(self.input_file)
                self.assertEqual(report["status"], "invalid")
                self.assertIs(report["valid"], False)
                self.assertTrue(self.diagnostics(report, severity="error"))
            with self.subTest(chunk=value):
                # Execution ignores a chunk size that is not positive, as it always has: the plan of
                # such a run is the plan of the run without one. An infinite one is refused
                pipeline = pylasr.summarise()
                pipeline.set_chunk(value)
                if value == float("inf"):
                    self.assert_error(pipeline.plan(self.input_file), "invalid_configuration")
                else:
                    self.assertEqual(pipeline.plan(self.input_file), pylasr.summarise().plan(self.input_file))
                    self.assertTrue(pipeline.execute(self.input_file)["success"])
        self.assertEqual(pylasr.rasterize(0, 0, ["max"]).plan(self.input_file)["status"],
                         "invalid")
        missing = self.root / "missing" / "output.las"
        self.assertEqual(pylasr.write_las(str(missing)).plan(self.input_file)["status"], "invalid")
        self.assertFalse(missing.parent.exists())

    def test_remote_inputs_are_not_downloaded_or_certified(self):
        report = pylasr.summarise().plan("https://example.invalid/points.copc.laz")
        self.assertEqual(report["status"], "incomplete")
        self.assertIsNone(report["valid"])
        self.assertTrue(self.diagnostics(report, severity="deferred"))
        self.assertEqual(list(self.root.iterdir()), [])

    def test_collections_in_several_crs_are_planned_with_a_warning(self):
        extdata = self.fixture.parent
        report = pylasr.summarise().plan([self.input_file, str(extdata / "Topography.las")])
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertTrue(self.diagnostics(report, "mixed_crs", "warning"))
        self.assertEqual([chunk["crs"]["epsg"] for chunk in report["chunks"]], [26917, 2949])

    def test_window_lookup_tables_are_planned(self):
        mixed_conifer = str(self.fixture.parent / "MixedConifer.las")
        lut = [2.0 + 0.05 * i for i in range(80)]
        pipeline = pylasr.local_maximum(0, ws_lut=lut, ws_lut_min=0.0, ws_lut_step=0.5)
        report = pipeline.plan(mixed_conifer)
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertAlmostEqual(report["processing"]["effective"]["buffer"], max(lut))

    def test_area_of_interest_chunks_and_chunk_size(self):
        topography = str(self.fixture.parent / "Topography.las")
        aoi = ("MULTIPOLYGON(((273360 5274360, 273400 5274360, 273400 5274400, 273360 5274400, 273360 5274360)),"
               "((273600 5274600, 273640 5274600, 273640 5274640, 273600 5274640, 273600 5274600)))")

        def pipeline(chunk=0):
            p = pylasr.reader_polygons(aoi) + pylasr.write_las(str(self.root / "*.las"))
            p.set_sequential_strategy()
            p.set_progress(False)
            p.set_chunk(chunk)
            return p

        report = pipeline().plan(topography)
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertEqual(len(report["chunks"]), 2)
        self.assertEqual(report["stages"][0]["aoi_bounds"], [273360, 5274360, 273640, 5274640])
        for chunk in report["chunks"]:
            self.assertTrue(chunk["aoi"])
            self.assertTrue(chunk["query"])
            self.assertEqual(len(chunk["query_bounds"]), 4)
        # Each polygon is tiled on its own: half-metre tiles over two 40 m polygons are countable
        fine = pipeline(0.5).plan(topography)
        self.assertEqual(fine["status"], "valid", fine["diagnostics"])
        tiled = pipeline(20).plan(topography)
        self.assertEqual(tiled["status"], "valid", tiled["diagnostics"])
        self.assertEqual(len(tiled["chunks"]), 8)
        self.assertEqual(list(self.root.iterdir()), [])
        pipeline(20).execute(topography)
        planned = sorted(os.path.basename(path) for path in tiled["outputs"][0]["paths"])
        self.assertEqual(sorted(os.listdir(self.root)), planned)

    def test_queries_too_large_for_memory_are_not_certified(self):
        topography = str(self.fixture.parent / "Topography.las")
        reader = pylasr.reader_rectangles([273400], [5274400], [273500], [5274500])
        light = reader + pylasr.summarise()
        light.set_sequential_strategy()
        report = light.plan(topography)
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertEqual(len(report["chunks"]), 1)
        # A cloth of 1 mm over a hectare needs terabytes: execution splits the query on the
        # memory it then has, so the plan lists today's split without certifying it
        heavy = reader + pylasr.classify_with_csf(cloth_resolution=0.001)
        heavy.set_sequential_strategy()
        report = heavy.plan(topography)
        self.assertEqual(report["status"], "incomplete")
        self.assertTrue(self.diagnostics(report, "memory_sized_chunks", "deferred"))
        self.assertGreater(len(report["chunks"]), 1)

    def test_discarded_files_are_reported(self):
        valid = self.root / "valid.las"
        shutil.copyfile(self.fixture, valid)
        broken = self.root / "broken.las"
        broken.write_text("this is not a LAS file")
        report = pylasr.summarise().plan([str(valid), str(broken)])
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertEqual(len(report["inputs"]), 1)
        discarded = self.diagnostics(report, "input_discarded", "warning")
        self.assertEqual(len(discarded), 1)
        self.assertEqual(os.path.basename(discarded[0]["input"]), "broken.las")
        self.assertEqual(sorted(os.listdir(self.root)), ["broken.las", "valid.las"])

    def test_a_file_whose_lax_cannot_be_read_is_read_without_it(self):
        # The new LASlib throws where the former one printed that it cannot read the .lax: the file
        # was discarded, and it and its .lax stayed open
        las = self.root / "Megaplot.las"
        shutil.copyfile(self.fixture.parent / "Megaplot.las", las)
        lax = self.root / "Megaplot.lax"
        content = (self.fixture.parent / "Megaplot.lax").read_bytes()
        lax.write_bytes(content[: len(content) // 2])

        report = pylasr.summarise().plan(str(las))
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertEqual(len(report["inputs"]), 1)
        self.assertFalse(self.diagnostics(report, "input_discarded"))

        npoints = lambda result: next(item["summary"]["npoints"] for item in result["data"] if "summary" in item)
        self.assertEqual(npoints(pylasr.summarise().execute(str(las))), 81590)

        # The warning is written to the C stream of the process: that run is made in a child
        script = textwrap.dedent("""
            import sys
            sys.path.insert(0, sys.argv[1])
            import pylasr
            result = pylasr.summarise().execute(sys.argv[2])
            print("NPOINTS", next(item["summary"]["npoints"] for item in result["data"] if "summary" in item), flush=True)
        """)
        child = subprocess.run([sys.executable, "-c", script, os.path.dirname(pylasr.__file__), str(las)],
                               capture_output=True, text=True, timeout=300)
        diagnostic = child.stdout + child.stderr
        self.assertEqual(child.returncode, 0, diagnostic)
        self.assertIn("NPOINTS 81590", child.stdout, diagnostic)
        self.assertRegex(child.stderr, r"Megaplot\.lax.*The file is read without its spatial index")

        # Neither file was left open by the plan and the run of this process: Windows refuses to
        # delete an open file, /proc lists the open descriptors elsewhere
        if os.path.isdir("/proc/self/fd"):
            opened = [os.path.realpath(os.path.join("/proc/self/fd", fd)) for fd in os.listdir("/proc/self/fd")]
            self.assertFalse([path for path in opened if path.startswith(os.path.realpath(self.root))])
        las.unlink()
        lax.unlink()

    def test_ept_endpoints_defer_the_whole_collection(self):
        ept = str(self.fixture.parent / "ept-test-multi" / "ept.json")
        for files in ([ept], [self.input_file, ept]):
            with self.subTest(files=files):
                report = pylasr.summarise().plan(files)
                self.assertEqual(report["status"], "incomplete")
                self.assertIsNone(report["chunks"])
                self.assertTrue(self.diagnostics(report, "remote_metadata", "deferred"))
                self.assertEqual(len(report["inputs"]), len(files))

    def test_stages_and_options_without_a_model_are_reported(self):
        report = pylasr.summarise().plan(self.input_file)
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        for stage in report["stages"]:
            self.assertIs(stage["modeled"], True, stage)
            self.assertEqual(stage["unmodeled_options"], [])
        self.assertFalse(self.diagnostics(report, "unmodeled_stage"))
        self.assertFalse(self.diagnostics(report, "unmodeled_option"))

    def test_keep_latest_and_multichm_follow_their_stage(self):
        extdata = self.fixture.parent
        report = pylasr.keep_latest().plan(self.input_file)
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertEqual(report["stages"][1]["required_attributes"], ["gpstime"])
        absent = pylasr.keep_latest(use_attribute="Amplitude").plan(self.input_file)
        self.assert_error(absent, "missing_attribute")
        self.assertEqual(self.diagnostics(absent, "missing_attribute")[0]["attribute"], "Amplitude")

        mixed_conifer = str(extdata / "MixedConifer.las")
        self.assertEqual(pylasr.multichm().plan(mixed_conifer)["status"], "valid")
        # Without first returns the closed-stand gate of multichm stays open: nothing is required
        gate = pylasr.multichm(cover_min=0.6, depth_max=4.0)
        self.assertEqual(gate.plan(mixed_conifer)["status"], "valid")
        self.assertEqual(gate.plan(str(extdata / "pcd_binary.pcd"))["status"], "valid")

        chm = pylasr.rasterize(1, 1, ["max"])
        tops = pylasr.multichm()
        walker = pylasr.random_walker(chm, tops, max_cr=12.0)
        report = (chm + tops + walker).plan(mixed_conifer)
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertEqual(report["stages"][3]["required_buffer"], 12)

    def test_transform_crs_follows_its_stage(self):
        nocrs = str(self.fixture.parent / "nocrs.las")
        output = str(self.root / "*.las")
        pipeline = pylasr.transform_crs(32617) + pylasr.write_las(output)
        report = pipeline.plan(self.input_file)
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertEqual(report["stages"][0]["crs"]["epsg"], 26917)
        self.assertEqual(report["stages"][1]["crs"]["epsg"], 32617)
        self.assert_error(pipeline.plan(nocrs), "unknown_source_crs")
        assigned = pylasr.set_crs(26917) + pylasr.transform_crs(32617) + pylasr.write_las(output)
        self.assertEqual(assigned.plan(nocrs)["status"], "valid")
        heights = pylasr.transform_crs("EPSG:32617+5703") + pylasr.write_las(output)
        self.assert_error(heights.plan(self.input_file), "vertical_crs_missing")
        self.assertEqual(pylasr.transform_crs(32617).plan()["status"], "incomplete")
        self.assertEqual(list(self.root.iterdir()), [])

    def test_add_rgb_on_coloured_input_is_planned_as_a_noop(self):
        coloured = self.root / "coloured.las"
        (pylasr.add_rgb() + pylasr.write_las(str(coloured))).execute(self.input_file)
        # Execution keeps the colours of the file and succeeds
        again = self.root / "again.las"
        (pylasr.add_rgb() + pylasr.write_las(str(again))).execute(str(coloured))
        self.assertTrue(again.is_file())

        pipeline = pylasr.add_rgb() + pylasr.summarise(metrics=["R_mean"])
        report = pipeline.plan(str(coloured))
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertFalse(self.diagnostics(report, "attribute_collision"))
        existing = self.diagnostics(report, "attribute_exists", "warning")
        self.assertEqual(len(existing), 1)
        self.assertEqual(existing[0]["stage"], "add_rgb")
        report = pipeline.plan(self.input_file)
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertFalse(self.diagnostics(report, "attribute_exists"))

    def test_pcd_reader_restrictions_are_errors(self):
        extdata = self.fixture.parent
        tiles = []
        for name in ("a", "b"):
            shutil.copyfile(extdata / "pcd_binary.pcd", self.root / (name + ".pcd"))
            shutil.copyfile(extdata / "pcd_binary.bbox", self.root / (name + ".bbox"))
            tiles.append(str(self.root / (name + ".pcd")))
        contents = sorted(os.listdir(self.root))

        def filtered():
            return pylasr.reader_coverage(filter=["Z > 5"]) + pylasr.summarise(), tiles[0]

        def buffered():
            pipeline = pylasr.summarise()
            pipeline.set_buffer(5)
            return pipeline, tiles

        def merged():
            reader = pylasr.reader_rectangles([-120], [-24], [-118], [-22])
            return reader + pylasr.summarise(), tiles

        cases = (("pcd_reader_filter", filtered, "Filters are not enabled for PCD files yet"),
                 ("pcd_reader_buffer", buffered, "PCD file reader cannot read buffered PCD files yet"),
                 ("pcd_reader_multiple_files", merged, "PCD file reader cannot read multiple PCD files yet"))
        for code, make, message in cases:
            with self.subTest(code=code):
                pipeline, files = make()
                pipeline.set_sequential_strategy()
                report = pipeline.plan(files)
                self.assert_error(report, code)
                self.assertIn(message, self.diagnostics(report, code, "error")[0]["message"])
                pipeline, files = make()
                pipeline.set_sequential_strategy()
                pipeline.set_progress(False)
                with self.assertRaisesRegex(Exception, message):
                    pipeline.execute(files)
        single = pylasr.summarise()
        single.set_sequential_strategy()
        self.assertEqual(single.plan(tiles[0])["status"], "valid")
        self.assertEqual(sorted(os.listdir(self.root)), contents)

    @unittest.skipIf(os.name == "nt", "hard and symbolic links need privileges on Windows")
    def test_outputs_are_matched_under_any_of_their_names(self):
        source = self.root / "input.las"
        shutil.copyfile(self.fixture, source)
        hard = self.root / "hard.las"
        soft = self.root / "soft.las"
        os.link(source, hard)
        os.symlink(source, soft)
        for output in (hard, soft):
            with self.subTest(output=output.name):
                report = pylasr.write_las(str(output)).plan(str(source))
                self.assert_error(report, "output_overwrites_input")
        first = self.root / "first.tif"
        second = self.root / "second.tif"
        first.write_bytes(b"an existing raster")
        os.link(first, second)
        pipeline = (pylasr.rasterize(1, 1, ["max"], ofile=str(first))
                    + pylasr.rasterize(1, 1, ["min"], ofile=str(second)))
        report = pipeline.plan(str(source))
        self.assert_error(report, "output_collision")
        self.assertIn("filesystem alias", self.diagnostics(report, "output_collision")[0]["message"])
        self.assertEqual(first.read_bytes(), b"an existing raster")
        self.assertEqual(source.read_bytes(), self.fixture.read_bytes())

    def test_checkpoint_options_defer_the_plan_only_when_they_are_set(self):
        output = str(self.root / "*.las")
        job = self.root / "job"
        pipeline = pylasr.write_las(output)
        self.assertEqual(pipeline.plan(self.input_file)["status"], "valid")
        for resume in (False, True):
            with self.subTest(resume=resume):
                pipeline.set_checkpoint(str(job), resume)
                report = pipeline.plan(self.input_file)
                self.assertEqual(report["status"], "incomplete")
                self.assertEqual([item["code"] for item in self.diagnostics(report, severity="deferred")],
                                 ["checkpoint_validation_deferred"])
                self.assertFalse(self.diagnostics(report, "unmodeled_option"))
        # 'resume' without a checkpoint is refused by execution itself
        pipeline.set_checkpoint("", True)
        report = pipeline.plan(self.input_file)
        self.assert_error(report, "invalid_configuration")
        self.assertIn("'resume' requires a checkpoint directory",
                      self.diagnostics(report, "invalid_configuration")[0]["message"])
        self.assertEqual(list(self.root.iterdir()), [])

    def test_planning_builds_no_transformation_that_could_download_grids(self):
        # Two files in datums that PROJ relates with grids it does not ship (NAD27 and NAD83)
        nad27 = self.root / "nad27.las"
        (pylasr.set_crs(26717) + pylasr.write_las(str(nad27))).execute(self.input_file)
        # PROJ reads PROJ_NETWORK when it starts, so the plans are made by another process. Its
        # network endpoint is a local port nothing listens on, and its cache an empty directory:
        # a plan that asked for a grid would create the cache there
        cache = self.root / "proj"
        cache.mkdir()
        script = textwrap.dedent("""
            import json, sys
            sys.path.insert(0, sys.argv[1])
            import pylasr
            inputs = sys.argv[2:]
            plans = {
                "mixed": pylasr.summarise().plan(inputs),
                "raster": pylasr.rasterize(5, 5, ["max"]).plan(inputs),
                "reprojected": (pylasr.transform_crs(4326) + pylasr.summarise()).plan(inputs[0]),
                "without_inputs": pylasr.transform_crs(4326).plan(),
                "one_crs": pylasr.summarise().plan(inputs[0]),
            }
            print("PLANS " + json.dumps({name: [plan["status"]] + [item["code"] for item in plan["diagnostics"]]
                                         for name, plan in plans.items()}))
        """)
        environment = dict(os.environ, PROJ_NETWORK="ON", PROJ_NETWORK_ENDPOINT="http://127.0.0.1:1",
                           PROJ_USER_WRITABLE_DIRECTORY=str(cache))
        result = subprocess.run([sys.executable, "-c", script, os.path.dirname(pylasr.__file__),
                                 self.input_file, str(nad27)],
                                env=environment, capture_output=True, text=True, timeout=300)
        lines = [line for line in result.stdout.splitlines() if line.startswith("PLANS ")]
        self.assertEqual(len(lines), 1, result.stdout + result.stderr)
        deferred = ["incomplete", "proj_network"]
        self.assertEqual(json.loads(lines[0][6:]),
                         {"mixed": deferred, "raster": deferred, "reprojected": deferred,
                          "without_inputs": ["incomplete", "missing_inputs", "proj_network"],
                          "one_crs": ["valid"]})
        self.assertEqual(list(cache.iterdir()), [])

    def test_write_las_is_planned_with_the_format_its_writer_accepts(self):
        output = str(self.root / "*.las")
        las14 = str(self.fixture.parent / "las14_pdrf6.laz")
        refused = [
            (pylasr.write_las(output, version=2), las14, "pdrf > 5 is not compatible with version < 4"),
            (pylasr.add_rgb() + pylasr.write_las(output, version=1), self.input_file,
             "pdrf > 1 is not compatible with version < 2"),
            (pylasr.write_las(output, pdrf=4), self.input_file, "pdrf > 3 is not compatible with version < 3"),
        ]
        for pipeline, inputs, pattern in refused:
            with self.subTest(pattern=pattern):
                report = pipeline.plan(inputs)
                self.assert_error(report, "invalid_las_format")
                self.assertIn(pattern, self.diagnostics(report, "invalid_las_format")[0]["message"])
                with self.assertRaisesRegex(ValueError, pattern):
                    pipeline.execute(inputs)
        accepted = [
            (pylasr.write_las(output, version=1), self.input_file),
            (pylasr.write_las(output, pdrf=6), self.input_file),
            (pylasr.add_rgb() + pylasr.write_las(output, version=2), self.input_file),
            (pylasr.write_las(output, pdrf=1), las14),
            (pylasr.write_las(output), las14),
        ]
        for pipeline, inputs in accepted:
            report = pipeline.plan(inputs)
            self.assertEqual(report["status"], "valid", report["diagnostics"])
            self.assertFalse(self.diagnostics(report, "invalid_las_format"))
        self.assertEqual(list(self.root.iterdir()), [])

    def test_independent_files_are_planned_as_the_jobs_execution_runs(self):
        files = []
        for name in ("survey_2023", "survey_2024"):
            path = self.root / f"{name}.las"
            shutil.copyfile(self.fixture, path)
            files.append(str(path))
        output = self.root / "out"
        output.mkdir()
        template = str(output / "*.las")

        # Unused, the mode changes nothing: it is written in every configuration
        pipeline = pylasr.triangulate() + pylasr.write_las(template)
        default = pipeline.plan(files)
        self.assertEqual(default["status"], "valid", default["diagnostics"])
        self.assertIs(default["processing"]["effective"]["independent_files"], False)
        self.assertEqual(default["processing"]["effective"]["buffer"], 20)
        self.assertEqual(len(default["chunks"][0]["neighbor_files"]), 1)

        # Used, each file is a job read alone and without the buffer the stages ask for
        pipeline.set_independent_files(True)
        report = pipeline.plan(files)
        self.assertEqual(report["status"], "valid", report["diagnostics"])
        self.assertIs(report["processing"]["requested"]["independent_files"], True)
        self.assertIs(report["processing"]["effective"]["independent_files"], True)
        self.assertEqual(report["processing"]["effective"]["buffer"], 0)
        self.assertEqual(report["capabilities"]["required_buffer"], 0)
        self.assertEqual([chunk["neighbor_files"] for chunk in report["chunks"]], [[], []])
        self.assertEqual([chunk["buffer"] for chunk in report["chunks"]], [0, 0])
        self.assertEqual(len(self.diagnostics(report, "buffer_disabled", "warning")), 1)
        self.assertFalse(self.diagnostics(report, "buffer_adjusted"))
        self.assertFalse(self.diagnostics(report, "unmodeled_option"))
        written = next(item for item in report["outputs"] if item["stage"] == "write_las")
        self.assertEqual(sorted(Path(path).name for path in written["paths"]),
                         ["survey_2023.las", "survey_2024.las"])

        # A raster that is not written per file receives every job
        merged = pylasr.rasterize(1, 1, ["max"], ofile=str(output / "chm.tif"))
        merged.set_independent_files(True)
        self.assertEqual(len(self.diagnostics(merged.plan(files), "independent_overlap", "warning")), 1)
        per_file = pylasr.rasterize(1, 1, ["max"], ofile=str(output / "*.tif"))
        per_file.set_independent_files(True)
        self.assertFalse(self.diagnostics(per_file.plan(files), "independent_overlap"))

        # What execution refuses of the mode is an error of the plan, in the words of execution
        same = []
        for year, source in zip(("2023", "2024"), files):
            (self.root / year).mkdir()
            shutil.copyfile(source, self.root / year / "tile.las")
            same.append(str(self.root / year / "tile.las"))
        ept = self.fixture.parent / "ept-test-multi"
        shutil.copytree(ept, self.root / "other")
        endpoints = [str(ept / "ept.json"), str(self.root / "other" / "ept.json")]
        buffered = pylasr.summarise()
        buffered.set_buffer(1)
        refused = [
            (pylasr.keep_latest() + pylasr.write_las(template), files, "keep_latest compares the acquisitions"),
            (pylasr.reader_rectangles([0], [0], [1], [1]) + pylasr.summarise(), files,
             "independent_files cannot be combined with spatial-query readers"),
            (buffered, files, "independent_files requires buffer = 0 and chunk = 0"),
            (pylasr.write_las(template), same, r"2023/tile\.las' and '.*2024/tile\.las' would both write"),
            (pylasr.write_las(template), endpoints, "Every EPT endpoint is named 'ept'"),
        ]
        for pipeline, inputs, pattern in refused:
            with self.subTest(pattern=pattern):
                pipeline.set_independent_files(True)
                report = pipeline.plan(inputs)
                self.assert_error(report, "invalid_configuration")
                self.assertRegex(self.diagnostics(report, "invalid_configuration")[0]["message"], pattern)
                with self.assertRaisesRegex(ValueError, pattern):
                    pipeline.execute(inputs)

        # Without a wildcard the jobs do not compete for a name, and inputs that are not opened
        # stay deferred, without the buffer of the stages
        merged = pylasr.write_las(str(output / "merged.las"))
        merged.set_independent_files(True)
        self.assertEqual(merged.plan(same)["status"], "valid")
        deferred = pylasr.triangulate() + pylasr.write_las(str(output / "merged.las"))
        deferred.set_independent_files(True)
        report = deferred.plan(endpoints)
        self.assertEqual(report["status"], "incomplete")
        self.assertEqual(report["processing"]["effective"]["buffer"], 0)
        self.assertEqual(len(self.diagnostics(report, "buffer_disabled", "warning")), 1)
        without_inputs = pylasr.keep_latest()
        without_inputs.set_independent_files(True)
        self.assert_error(without_inputs.plan(), "invalid_configuration")

        # A local file given with a remote one is not opened, and execution leaves it out when it
        # cannot read it: a name it shares with another input is named, never certified
        writer = pylasr.write_las(template)
        writer.set_independent_files(True)
        for inputs in ([same[0], "https://example.invalid/2024/tile.laz"],
                       same + ["https://example.invalid/other.laz"]):
            with self.subTest(inputs=inputs):
                report = writer.plan(inputs)
                self.assertEqual(report["status"], "incomplete")
                names = self.diagnostics(report, "independent_output_names", "deferred")
                self.assertEqual(len(names), 1, report["diagnostics"])
                self.assertIn("would both write", names[0]["message"])
        report = writer.plan(files + ["https://example.invalid/tile.laz"])
        self.assertEqual(report["status"], "incomplete")
        self.assertFalse(self.diagnostics(report, "independent_output_names"))
        self.assertEqual(list(output.iterdir()), [])

    @unittest.skipUnless(pylasr is not None and pylasr.has_omp_support(), "requires OpenMP")
    def test_an_ept_endpoint_execution_may_cut_is_planned_without_its_chunks(self):
        ept = str(self.fixture.parent / "ept-test-seam" / "ept.json")

        def cut(pipeline, concurrent=True):
            if concurrent:
                pipeline.set_concurrent_files_strategy(2)
            else:
                pipeline.set_sequential_strategy()
            report = pipeline.plan(ept)
            self.assertEqual(report["status"], "incomplete")
            self.assertIsNone(report["chunks"])
            return bool(self.diagnostics(report, "ept_partitioned_chunks", "deferred"))

        # No stage can tell the cells from the chunks: execution may cut the endpoint
        self.assertTrue(cut(pylasr.summarise()))
        self.assertFalse(cut(pylasr.summarise(), concurrent=False))
        # A row of metrics per chunk, a file per chunk or a raster without the buffer its pixels
        # need keep the chunks, and so do a chunk size and independent files
        self.assertFalse(cut(pylasr.summarise(metrics=["z_max"])))
        self.assertFalse(cut(pylasr.write_las(str(self.root / "*.las"))))
        raster = pylasr.rasterize(1, 1, ["max"], ofile=str(self.root / "max.tif"))
        self.assertFalse(cut(raster))
        raster.set_buffer(1)
        self.assertTrue(cut(raster))
        chunked = pylasr.summarise()
        chunked.set_chunk(50)
        self.assertFalse(cut(chunked))
        independent = pylasr.summarise()
        independent.set_independent_files(True)
        self.assertFalse(cut(independent))
        self.assertEqual(list(self.root.iterdir()), [])


    def test_experimental_copc_writer_options_count_only_when_it_is_on(self):
        # write_copc() writes experimental_writer and max_extra_depth in every configuration:
        # with the writer off they change nothing
        output = self.root / "result_*.copc.laz"
        report = pylasr.write_copc(str(output)).plan(self.input_file)
        self.assertEqual(report["status"], "valid")
        self.assertFalse(self.diagnostics(report, "unmodeled_option"))

        # With the writer on, the planner has no model for it and says so once
        pipeline = pylasr.write_copc(str(output), experimental_writer=True, max_points_per_chunk=100000)
        report = pipeline.plan(self.input_file)
        self.assertEqual(report["status"], "incomplete")
        options = self.diagnostics(report, "unmodeled_option", "deferred")
        self.assertEqual([item["option"] for item in options], ["experimental_writer"])
        self.assertEqual(os.listdir(self.root), [])

if __name__ == "__main__":
    unittest.main()
