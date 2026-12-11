"""File isolation must be shared by the Python and JSON execution paths."""

import json
import os
import shutil
import tempfile
import unittest
from pathlib import Path

import pylasr


class TestIndependentFiles(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        source = Path(__file__).resolve().parents[2] / "inst/extdata/Example.las"
        files = [self.root / "survey_2023.las", self.root / "survey_2024.las"]
        for file in files:
            shutil.copyfile(source, file)
        self.files = [str(file) for file in files]

    def stage_result(self, result, name):
        self.assertTrue(result["success"])
        return next(item[name] for item in result["data"] if name in item)

    def test_summary_and_writers(self):
        for parallel in [False, True]:
            with self.subTest(parallel=parallel):
                pipeline = pylasr.summarise() + pylasr.write_las(str(self.root / "*_copy.laz"))
                if parallel and pylasr.has_omp_support():
                    pipeline.set_concurrent_files_strategy(2)
                else:
                    pipeline.set_sequential_strategy()
                pipeline.set_independent_files(True)
                result = pipeline.execute(self.files)
                self.assertEqual(self.stage_result(result, "summary")["npoints"], 60)
                files = self.stage_result(result, "write_las")
                self.assertEqual(sorted(Path(file).name for file in files), [
                    "survey_2023_copy.laz", "survey_2024_copy.laz"
                ])
                for file in files:
                    result = pylasr.summarise().execute(file)
                    self.assertEqual(self.stage_result(result, "summary")["npoints"], 30)

        # Turning the option off restores the existing spatial-collection behavior.
        default = pylasr.summarise()
        default.set_independent_files(False)
        result = default.execute(self.files)
        self.assertEqual(self.stage_result(result, "summary")["npoints"], 120)

    def test_json_option(self):
        pipeline = pylasr.summarise()
        pipeline.set_files(self.files)
        pipeline.set_independent_files(True)
        path = self.root / "pipeline.json"
        pipeline.write_json(str(path))
        config = json.loads(path.read_text())
        self.assertTrue(config["processing"]["independent_files"])
        self.assertTrue(config["pipeline"][0]["independent_files"])

        # The public JSON option works without a duplicate catalog field.
        del config["pipeline"][0]["independent_files"]
        path.write_text(json.dumps(config))
        result = pylasr.execute(str(path))
        self.assertEqual(self.stage_result(result, "summary")["npoints"], 60)

        # Direct catalog configurations are also accepted.
        del config["processing"]["independent_files"]
        config["pipeline"][0]["independent_files"] = True
        path.write_text(json.dumps(config))
        result = pylasr.execute(str(path))
        self.assertEqual(self.stage_result(result, "summary")["npoints"], 60)

    def test_reject_json_conflicts(self):
        for option in ["buffer", "chunk"]:
            for scope in ["processing", "catalog"]:
                with self.subTest(option=option, scope=scope):
                    pipeline = pylasr.summarise()
                    pipeline.set_files(self.files)
                    pipeline.set_independent_files(True)
                    path = self.root / "invalid.json"
                    pipeline.write_json(str(path))
                    config = json.loads(path.read_text())
                    target = config["processing"] if scope == "processing" else config["pipeline"][0]
                    target[option] = 0.5
                    path.write_text(json.dumps(config))
                    with self.assertRaisesRegex(
                        ValueError, "independent_files requires buffer = 0 and chunk = 0"
                    ):
                        pylasr.execute(str(path))

    def test_reject_python_conflicts(self):
        for option in ["buffer", "chunk"]:
            with self.subTest(option=option):
                pipeline = pylasr.summarise()
                pipeline.set_independent_files(True)
                getattr(pipeline, "set_" + option)(1)
                with self.assertRaisesRegex(
                    ValueError, "independent_files requires buffer = 0 and chunk = 0"
                ):
                    pipeline.execute(self.files)

    def test_reject_spatial_queries(self):
        pipeline = pylasr.reader_rectangles([0], [0], [1], [1]) + pylasr.summarise()
        pipeline.set_independent_files(True)
        with self.assertRaisesRegex(
            ValueError, "independent_files cannot be combined with spatial-query readers"
        ):
            pipeline.execute(self.files)

    def test_reject_same_named_inputs(self):
        # Two acquisitions of the same tile, as surveys name their tiles alike
        same = []
        for year, source in zip(["2023", "2024"], self.files):
            (self.root / year).mkdir()
            shutil.copyfile(source, self.root / year / "tile.las")
            same.append(str(self.root / year / "tile.las"))
        output = self.root / "output"
        output.mkdir()

        # Both jobs would write output/tile.laz: the second one used to overwrite the first
        writers = [
            pylasr.write_las(str(output / "*.laz")),
            pylasr.rasterize(res=5, window=5, ofile=str(output / "merged.tif"))
            + pylasr.write_las(str(output / "*.laz")),
        ]
        for pipeline in writers:
            pipeline.set_independent_files(True)
            with self.assertRaisesRegex(
                ValueError,
                r"independent_files: '.*2023/tile\.las' and '.*2024/tile\.las' would both write '.*tile\.laz'",
            ):
                pipeline.execute(same)
            self.assertEqual(list(output.iterdir()), [])

        # Without a wildcard the jobs do not compete for a name
        pipeline = pylasr.summarise() + pylasr.write_las(str(self.root / "merged.las"))
        pipeline.set_independent_files(True)
        result = pipeline.execute(same)
        self.assertEqual(self.stage_result(result, "summary")["npoints"], 60)
        result = pylasr.summarise().execute(str(self.root / "merged.las"))
        self.assertEqual(self.stage_result(result, "summary")["npoints"], 60)

    def test_reject_keep_latest(self):
        pipeline = pylasr.keep_latest(res=2.0) + pylasr.summarise()
        pipeline.set_independent_files(True)
        with self.assertRaisesRegex(
            ValueError, "keep_latest compares the acquisitions that share a chunk"
        ):
            pipeline.execute(self.files)

    def test_reject_area_of_interest(self):
        # Large enough to hold the files wherever they are
        aoi = "POLYGON((-1e7 -1e7, 1e7 -1e7, 1e7 1e7, -1e7 1e7, -1e7 -1e7))"
        message = "independent_files cannot be combined with spatial-query readers"

        # The area of interest reads the files as a spatial collection: both overlap it entirely
        pipeline = pylasr.reader_polygons(aoi=aoi) + pylasr.summarise()
        result = pipeline.execute(self.files)
        self.assertEqual(self.stage_result(result, "summary")["npoints"], 60)

        pipeline.set_independent_files(True)
        with self.assertRaisesRegex(ValueError, message):
            pipeline.execute(self.files)

        # An area of interest without the queries of its polygons, as a hand-written JSON can hold
        pipeline.set_files(self.files)
        path = self.root / "aoi.json"
        pipeline.write_json(str(path))
        config = json.loads(path.read_text())
        reader = next(stage for stage in config["pipeline"] if stage["algoname"] == "reader")
        self.assertTrue(reader["aoi"])
        for key in ["xmin", "ymin", "xmax", "ymax"]:
            del reader[key]
        path.write_text(json.dumps(config))
        with self.assertRaisesRegex(ValueError, message):
            pylasr.execute(str(path))

    def test_memory_does_not_tile_the_files(self):
        # The chunks of a spatial collection are sized on the memory. An independent file stays
        # one job: a tile would read every file it overlaps
        pipeline = pylasr.rasterize(res=1, window=1) + pylasr.summarise()
        pipeline.set_sequential_strategy()
        pipeline.set_files(self.files)
        pipeline.set_independent_files(True)
        path = self.root / "pipeline.json"
        pipeline.write_json(str(path))
        config = json.loads(path.read_text())
        log = self.root / "log.txt"
        config["processing"]["log_file"] = str(log)
        path.write_text(json.dumps(config))

        result = pylasr.execute(str(path))
        self.assertEqual(self.stage_result(result, "summary")["npoints"], 60)
        lines = log.read_text().splitlines()
        self.assertIn("  Chunks not sized: independent files", lines)
        self.assertIn("  Chunks: 2", lines)

    def test_ept_endpoints(self):
        source = Path(__file__).resolve().parents[2] / "inst/extdata/ept-test-multi"
        if not (source / "ept.json").exists():
            self.skipTest("EPT test endpoint not found")
        endpoints = []
        for name in ["first", "second"]:
            shutil.copytree(source, self.root / name)
            endpoints.append(str(self.root / name / "ept.json"))

        def npoints(files, independent):
            pipeline = pylasr.summarise()
            pipeline.set_sequential_strategy()
            pipeline.set_independent_files(independent)
            return self.stage_result(pipeline.execute(files), "summary")["npoints"]

        # A LAS file holding the same points as the endpoint
        las = str(self.root / "copy.las")
        self.assertTrue(pylasr.write_las(las).execute(endpoints[0])["success"])
        one_endpoint = npoints(endpoints[0], False)
        one_file = npoints(las, False)

        # Read as a spatial collection, the file and the endpoint are merged in each other's chunk.
        # Each endpoint is one independent job
        self.assertEqual(npoints([las, endpoints[0]], False), 2 * (one_file + one_endpoint))
        self.assertEqual(npoints([las, endpoints[0]], True), one_file + one_endpoint)
        self.assertEqual(npoints(endpoints, True), 2 * one_endpoint)

        output = self.root / "output"
        output.mkdir()
        pipeline = pylasr.write_las(str(output / "*.laz"))
        pipeline.set_sequential_strategy()
        pipeline.set_independent_files(True)
        files = self.stage_result(pipeline.execute([las, endpoints[0]]), "write_las")
        self.assertEqual([Path(file).name for file in files], ["copy.laz", "ept.laz"])
        for file in files:
            os.remove(file)

        # Two endpoints are both named 'ept' and cannot share a wildcard output
        with self.assertRaisesRegex(ValueError, "Every EPT endpoint is named 'ept'"):
            pipeline.execute(endpoints)
        self.assertEqual(list(output.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
