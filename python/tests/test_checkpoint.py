"""Checkpoint reuse and recovery must survive a real process interruption."""

from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time
import unittest

import pylasr


def checkpoint_pipeline(output, state, resume=False, changed=False, extension="laz"):
    pattern = str(Path(output) / f"*.{extension}")
    writer = pylasr.write_pcd(pattern) if extension == "pcd" else pylasr.write_las(pattern)
    pipeline = (pylasr.reader_coverage(filter=["Z > -99999"]) + writer
                if changed else writer)
    pipeline.set_sequential_strategy()
    pipeline.set_progress(False)
    pipeline.set_checkpoint(str(state), resume=resume)
    return pipeline


def two_writers_pipeline(mode, output, state):
    """Two writers: one LAZ file each for all the chunks, or one LAS file each per chunk with a checkpoint."""
    if mode == "merged":
        pipeline = (pylasr.write_las(str(Path(output) / "a.laz")) +
                    pylasr.write_las(str(Path(output) / "b.laz")))
    else:
        pipeline = (pylasr.write_las(str(Path(output) / "*_a.las")) +
                    pylasr.write_las(str(Path(output) / "*_b.las")))
        pipeline.set_checkpoint(str(state))
    pipeline.set_sequential_strategy()
    pipeline.set_progress(False)
    return pipeline


def gdal_pipeline(kind, output, state, resume=False):
    """One raster or vector file per chunk, which GDAL finishes writing when it closes it."""
    if kind == "raster":
        pipeline = pylasr.rasterize(0.1, 0.1, ["max"], ofile=str(Path(output) / "*.tif"))
    elif kind == "triangulation":
        pipeline = pylasr.triangulate(0, ofile=str(Path(output) / "*.gpkg"))
    else:
        pipeline = pylasr.hull(str(Path(output) / "*.gpkg"))
    pipeline.set_sequential_strategy()
    pipeline.set_progress(False)
    pipeline.set_checkpoint(str(state), resume=resume)
    return pipeline


class TestCheckpoint(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="pylasr-checkpoint-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.inputs = self.root / "input"
        self.outputs = self.root / "output"
        self.inputs.mkdir()
        self.outputs.mkdir()
        self.state = self.root / "checkpoint"
        self.data = Path(__file__).resolve().parents[2] / "inst" / "extdata"

    def make_inputs(self, count=3, name="Example.las"):
        files = [self.inputs / f"tile_{i:02d}.las" for i in range(count)]
        for path in files:
            shutil.copyfile(self.data / name, path)
        return [str(path) for path in files]

    def pipeline(self, resume=False, changed=False):
        return checkpoint_pipeline(self.outputs, self.state, resume, changed)

    def written_files(self, result):
        self.assertTrue(result["success"])
        writers = [stage["write_las"] for stage in result["data"]
                   if "write_las" in stage]
        self.assertEqual(len(writers), 1)
        return writers[0]

    def assert_same_files(self, actual, expected):
        self.assertEqual(len(actual), len(expected))
        for actual_path, expected_path in zip(actual, expected):
            # MSYS2 Python and C++ use different Windows path separators.
            self.assertTrue(os.path.samefile(actual_path, expected_path),
                            f"{actual_path!r} does not identify {expected_path!r}")

    @staticmethod
    def snapshot(paths, age=False):
        snapshots = {}
        for index, path in enumerate(paths):
            path = Path(path)
            if age:
                # A rewrite cannot accidentally retain an identical timestamp
                # on filesystems with coarse modification-time resolution.
                stamp = 1600000000000000000 + index * 1000000000
                os.utime(path, ns=(stamp, stamp))
            snapshots[str(path)] = (
                path.stat().st_mtime_ns,
                hashlib.sha256(path.read_bytes()).hexdigest(),
            )
        return snapshots

    @staticmethod
    def point_count(path):
        with open(path, "rb") as stream:
            header = stream.read(375)
        if header[:4] != b"LASF":
            raise AssertionError(f"Invalid LAS/LAZ header: {path}")
        legacy = struct.unpack_from("<I", header, 107)[0]
        if header[25] >= 4 and len(header) >= 255:
            extended = struct.unpack_from("<Q", header, 247)[0]
            return extended or legacy
        return legacy

    def test_complete_resume_preserves_results_and_outputs(self):
        files = self.make_inputs()
        first = self.written_files(self.pipeline().execute(files))
        self.assert_same_files(first, [self.outputs / f"tile_{i:02d}.laz"
                                       for i in range(len(files))])
        original = self.snapshot(first, age=True)
        self.assertEqual(len(list((self.state / "completed").glob("*.json"))), 3)

        # Reconstructing the pipeline generates new stage UIDs but an identical
        # job must still reuse its completed outputs.
        resumed = self.written_files(self.pipeline(resume=True).execute(files))
        self.assertEqual(resumed, first)
        self.assertEqual(self.snapshot(resumed), original)

    def test_default_json_paths_are_unique(self):
        pipeline = self.pipeline()
        pipeline.set_files(self.make_inputs())
        first = Path(pipeline.write_json())
        self.addCleanup(first.unlink, missing_ok=True)
        first_contents = first.read_text()
        second = Path(pipeline.write_json())
        self.addCleanup(second.unlink, missing_ok=True)
        self.assertNotEqual(first, second)
        self.assertEqual(first.read_text(), first_contents)
        config = json.loads(first_contents)
        self.assertEqual(json.loads(second.read_text())["processing"], config["processing"])
        self.assertEqual(config["processing"]["checkpoint"], str(self.state))
        self.assertFalse(config["processing"]["resume"])

    def test_changed_pipeline_and_input_are_rejected_without_rewriting(self):
        files = self.make_inputs()
        first = self.written_files(self.pipeline().execute(files))
        original = self.snapshot(first, age=True)
        with self.assertRaisesRegex(ValueError, "inputs, pipeline.*changed"):
            self.pipeline(resume=True, changed=True).execute(files)
        self.assertEqual(self.snapshot(first), original)

        # Keep both size and modification time: the input fingerprint must
        # detect a same-size content change, not just a filesystem timestamp.
        path = Path(files[0])
        stat = path.stat()
        with path.open("r+b") as stream:
            stream.seek(-1, os.SEEK_END)
            previous = stream.read(1)
            stream.seek(-1, os.SEEK_END)
            stream.write(bytes([previous[0] ^ 1]))
        os.utime(path, ns=(stat.st_atime_ns, stat.st_mtime_ns))
        self.assertEqual(path.stat().st_size, stat.st_size)
        with self.assertRaisesRegex(ValueError, "inputs, pipeline.*changed"):
            self.pipeline(resume=True).execute(files)
        self.assertEqual(self.snapshot(first), original)

    @unittest.skipUnless(os.name == "posix", "Requires POSIX file-size limits")
    def test_failed_writers_publish_no_receipt_and_can_resume(self):
        try:
            import resource
            import signal
        except ImportError:
            self.skipTest("resource and signal support is unavailable")
        if not hasattr(resource, "RLIMIT_FSIZE") or not hasattr(signal, "SIGXFSZ"):
            self.skipTest("File-size limits and SIGXFSZ are unavailable")

        files = self.make_inputs(1, "MixedConifer.las")
        expected_count = self.point_count(files[0])
        module = Path(pylasr.__file__).resolve()
        child_code = """
import json, pathlib, resource, signal, sys
sys.path.insert(0, sys.argv[1])
import pylasr
assert pathlib.Path(pylasr.__file__).resolve() == pathlib.Path(sys.argv[2])
sys.path.insert(0, sys.argv[3])
from test_checkpoint import checkpoint_pipeline
pipeline = checkpoint_pipeline(sys.argv[4], sys.argv[5], extension=sys.argv[6])
signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
resource.setrlimit(resource.RLIMIT_FSIZE, (65536, 65536))
try:
    pipeline.execute(json.loads(sys.argv[7]))
except Exception as error:
    print("EXPECTED_WRITE_FAILURE: " + str(error), flush=True)
    sys.exit(23)
print("UNEXPECTED_WRITE_SUCCESS", flush=True)
"""
        for extension in ("las", "laz", "copc.laz", "pcd"):
            with self.subTest(extension=extension):
                directory = self.outputs / extension
                directory.mkdir()
                state = self.root / f"state-{extension}"
                output = directory / f"tile_00.{extension}"
                # subprocess.run kills and waits for the child on timeout. The
                # parent's limits remain unchanged for the subsequent resume.
                child = subprocess.run(
                    [sys.executable, "-c", child_code, str(module.parent), str(module),
                     str(Path(__file__).resolve().parent), str(directory), str(state),
                     extension, json.dumps(files)],
                    capture_output=True, text=True, timeout=15,
                )
                diagnostic = child.stdout + child.stderr
                self.assertEqual(child.returncode, 23, diagnostic)
                self.assertIn("EXPECTED_WRITE_FAILURE:", diagnostic)
                self.assertTrue((state / "manifest.json").is_file())
                self.assertFalse(output.exists(), diagnostic)
                self.assertEqual(list((state / "completed").glob("*.json")), [])

                pipeline = checkpoint_pipeline(directory, state, resume=True,
                                               extension=extension)
                result = pipeline.execute(files)
                self.assertTrue(result["success"])
                writer = "write_pcd" if extension == "pcd" else "write_las"
                paths = [stage[writer] for stage in result["data"] if writer in stage]
                self.assertEqual(paths, [[str(output)]])
                self.assertGreater(output.stat().st_size, 65536)
                self.assertEqual(len(list((state / "completed").glob("*.json"))), 1)

                # Count decoded points, rather than trusting the output header.
                # This read is outside checkpoint mode, where summaries are valid.
                read = pylasr.summarise(metrics=["count"])
                read.set_sequential_strategy()
                read.set_progress(False)
                result = read.execute(str(output))
                self.assertTrue(result["success"])
                summary = next(stage["summary"] for stage in result["data"]
                               if "summary" in stage)
                self.assertEqual(summary["npoints"], expected_count)
                self.assertEqual(summary["metrics"]["count"], [expected_count])

    @unittest.skipUnless(os.name == "posix", "Requires POSIX file-size limits")
    def test_two_failing_writers_raise_the_first_error(self):
        # Both writers fail. The second one used to throw from the cleanup while the error of the
        # first one unwound the stack, and std::terminate() killed the process.
        try:
            import resource
            import signal
        except ImportError:
            self.skipTest("resource and signal support is unavailable")
        if not hasattr(resource, "RLIMIT_FSIZE") or not hasattr(signal, "SIGXFSZ"):
            self.skipTest("File-size limits and SIGXFSZ are unavailable")

        files = self.make_inputs(1, "MixedConifer.las")
        module = Path(pylasr.__file__).resolve()
        child_code = """
import json, pathlib, resource, signal, sys
sys.path.insert(0, sys.argv[1])
import pylasr
assert pathlib.Path(pylasr.__file__).resolve() == pathlib.Path(sys.argv[2])
sys.path.insert(0, sys.argv[3])
from test_checkpoint import two_writers_pipeline
pipeline = two_writers_pipeline(sys.argv[4], sys.argv[5], sys.argv[6])
signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
resource.setrlimit(resource.RLIMIT_FSIZE, (65536, 65536))
try:
    pipeline.execute(json.loads(sys.argv[7]))
except Exception as error:
    print("EXPECTED_WRITE_FAILURE: " + str(error), flush=True)
    sys.exit(23)
print("UNEXPECTED_WRITE_SUCCESS", flush=True)
"""
        # Merged LAZ files fail when they are finished, after the last chunk: the first one is the
        # error of the run. LAS files of a checkpointed chunk fail when a point is written: that is
        # the error, not the cleanup of the chunk, and the chunk is not receipted.
        expected = {
            "merged": "in 'write_las' while finishing the output: Failed to finalize LAS output: "
                      + str(self.outputs / "merged" / "a.laz"),
            "checkpoint": "in 'write_las' while processing a point: Failed to write a LAS point",
        }
        for mode, message in expected.items():
            with self.subTest(mode=mode):
                directory = self.outputs / mode
                directory.mkdir()
                state = self.root / f"state-{mode}"
                child = subprocess.run(
                    [sys.executable, "-c", child_code, str(module.parent), str(module),
                     str(Path(__file__).resolve().parent), mode, str(directory), str(state),
                     json.dumps(files)],
                    capture_output=True, text=True, timeout=30,
                )
                diagnostic = child.stdout + child.stderr
                self.assertEqual(child.returncode, 23, diagnostic)
                lines = [line for line in child.stdout.splitlines()
                         if line.startswith("EXPECTED_WRITE_FAILURE: ")]
                self.assertEqual(len(lines), 1, diagnostic)
                self.assertIn(message, lines[0])
                self.assertNotIn("b.laz", lines[0])
                if mode == "checkpoint":
                    self.assertEqual(list((state / "completed").glob("*.json")), [])
                    self.assertEqual([path.name for path in directory.iterdir()
                                      if not path.name.startswith(".")], [])

    @unittest.skipUnless(os.name == "posix", "Requires POSIX file-size limits")
    def test_unfinished_gdal_outputs_publish_no_receipt_and_can_resume(self):
        try:
            import resource
            import signal
        except ImportError:
            self.skipTest("resource and signal support is unavailable")
        if not hasattr(resource, "RLIMIT_FSIZE") or not hasattr(signal, "SIGXFSZ"):
            self.skipTest("File-size limits and SIGXFSZ are unavailable")

        files = self.make_inputs(1, "MixedConifer.las")
        module = Path(pylasr.__file__).resolve()
        child_code = """
import json, pathlib, resource, signal, sys
sys.path.insert(0, sys.argv[1])
import pylasr
assert pathlib.Path(pylasr.__file__).resolve() == pathlib.Path(sys.argv[2])
sys.path.insert(0, sys.argv[3])
from test_checkpoint import gdal_pipeline
pipeline = gdal_pipeline(sys.argv[6], sys.argv[4], sys.argv[5])
signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
limit = int(sys.argv[8])
resource.setrlimit(resource.RLIMIT_FSIZE, (limit, limit))
try:
    pipeline.execute(json.loads(sys.argv[7]))
except Exception as error:
    print("EXPECTED_WRITE_FAILURE: " + str(error), flush=True)
    sys.exit(23)
print("UNEXPECTED_WRITE_SUCCESS", flush=True)
"""

        def content(path):
            # A GeoPackage records when it was written: compare what it holds.
            if path.suffix == ".tif":
                return hashlib.sha256(path.read_bytes()).hexdigest()
            with closing(sqlite3.connect(f"{path.as_uri()}?mode=ro", uri=True)) as database:
                self.assertEqual(database.execute("PRAGMA integrity_check").fetchall(), [("ok",)])
                rows = database.execute("SELECT fid, geom FROM layer ORDER BY fid").fetchall()
            return [(fid, len(geom), hashlib.sha256(geom).hexdigest()) for fid, geom in rows]

        # triangulate() jitters the coordinates it is given with a seed of its own, so two
        # runs do not write the same triangles, nor a file of the same size.
        for kind, stage, extension, reproducible in (("raster", "rasterize", "tif", True),
                                                     ("triangulation", "triangulate", "gpkg", False),
                                                     ("hull", "hulls", "gpkg", True)):
            # What the complete file is, to know how much room it needs.
            reference = self.outputs / f"{kind}-reference"
            reference.mkdir()
            result = gdal_pipeline(kind, reference, self.root / f"state-{kind}-reference").execute(files)
            self.assertTrue(result["success"])
            complete = reference / f"tile_00.{extension}"
            size = complete.stat().st_size
            expected = content(complete)
            self.assertGreater(len(expected), 0)

            # One byte short of the room the file needs: the writes that fail are the last
            # ones, which GDAL makes when it flushes and closes the file. A fraction of it:
            # they fail while the stage writes.
            for limit in (size - 1 if reproducible else size // 2, min(65536, size // 2)):
                with self.subTest(kind=kind, limit=limit):
                    directory = self.outputs / f"{kind}-{limit}"
                    directory.mkdir()
                    state = self.root / f"state-{kind}-{limit}"
                    output = directory / f"tile_00.{extension}"
                    child = subprocess.run(
                        [sys.executable, "-c", child_code, str(module.parent), str(module),
                         str(Path(__file__).resolve().parent), str(directory), str(state),
                         kind, json.dumps(files), str(limit)],
                        capture_output=True, text=True, timeout=30,
                    )
                    diagnostic = child.stdout + child.stderr
                    self.assertEqual(child.returncode, 23, diagnostic)
                    self.assertIn("EXPECTED_WRITE_FAILURE:", diagnostic)
                    if limit == size - 1:
                        self.assertIn(f"in '{stage}' while writing the output", diagnostic)
                    self.assertTrue((state / "manifest.json").is_file())
                    self.assertFalse(output.exists(), diagnostic)
                    self.assertEqual(list((state / "completed").glob("*.json")), [])

                    result = gdal_pipeline(kind, directory, state, resume=True).execute(files)
                    self.assertTrue(result["success"])
                    paths = [entry[stage] for entry in result["data"] if stage in entry]
                    self.assertEqual(paths, [[str(output)]])
                    self.assertEqual(len(list((state / "completed").glob("*.json"))), 1)
                    self.assertEqual([path.name for path in directory.iterdir()], [output.name])
                    if reproducible:
                        self.assertEqual(output.stat().st_size, size)
                        self.assertEqual(content(output), expected)
                    else:
                        actual = content(output)
                        self.assertEqual([row[0] for row in actual], [row[0] for row in expected])
                        for row, complete_row in zip(actual, expected):
                            self.assertAlmostEqual(row[1] / complete_row[1], 1, delta=0.01)

    def test_killed_run_releases_lock_and_resumes_completed_chunks(self):
        files = self.make_inputs(12, "MixedConifer.las")
        module = Path(pylasr.__file__).resolve()
        child_code = (
            "import json, pathlib, sys; "
            "sys.path.insert(0, sys.argv[1]); import pylasr; "
            "assert pathlib.Path(pylasr.__file__).resolve() == pathlib.Path(sys.argv[2]); "
            "sys.path.insert(0, sys.argv[3]); "
            "from test_checkpoint import checkpoint_pipeline; "
            "pipeline = checkpoint_pipeline(sys.argv[4], sys.argv[5]); "
            "result = pipeline.execute(json.loads(sys.argv[6])); "
            "pathlib.Path(sys.argv[7]).write_text(json.dumps(result))"
        )
        log_path = self.root / "child.log"
        completed_dir = self.state / "completed"
        process = None
        with log_path.open("w") as log:
            try:
                process = subprocess.Popen(
                    [sys.executable, "-c", child_code, str(module.parent),
                     str(module), str(Path(__file__).resolve().parent),
                     str(self.outputs), str(self.state), json.dumps(files),
                     str(self.root / "child-result.json")],
                    stdout=log, stderr=subprocess.STDOUT,
                )
                deadline = time.monotonic() + 15
                while time.monotonic() < deadline:
                    receipts = list(completed_dir.glob("*.json"))
                    if receipts or process.poll() is not None:
                        break
                    time.sleep(0.002)
                self.assertIsNone(process.poll(), log_path.read_text())
                self.assertGreater(len(receipts), 0, "No chunk completed before the timeout")
                self.assertLess(len(receipts), len(files), "Child completed before interruption")

                # Another process must not resume a checkpoint that is active.
                with self.assertRaisesRegex(ValueError, "locked by another process"):
                    self.pipeline(resume=True).execute(files)
                process.kill()
                process.wait(timeout=10)
                self.assertNotEqual(process.returncode, 0)
            finally:
                if process is not None and process.poll() is None:
                    process.kill()
                    process.wait(timeout=10)

        # Publication is atomic, so inspect the final durable receipts only
        # after the killed child has exited. Unreceipted outputs may be retried.
        receipts = list(completed_dir.glob("*.json"))
        self.assertGreater(len(receipts), 0)
        self.assertLess(len(receipts), len(files))
        completed_outputs = []
        for path in receipts:
            receipt = json.loads(path.read_text())
            completed_outputs.extend(record["path"]
                                     for record in receipt["outputs"].values()
                                     if record["present"])
        self.assertEqual(len(completed_outputs), len(receipts))
        original = self.snapshot(completed_outputs, age=True)

        # Rebuild the same pipeline with the same engine, changing only resume.
        # Success also proves that killing the child released its lock.
        resumed = self.written_files(self.pipeline(resume=True).execute(files))
        expected = [str(self.outputs / f"tile_{i:02d}.laz") for i in range(len(files))]
        self.assert_same_files(resumed, expected)
        self.assertEqual(self.snapshot(completed_outputs), original)
        self.assertEqual(len(list(completed_dir.glob("*.json"))), len(files))
        # These copies overlap completely: normal spatial-collection semantics
        # include all copies in every chunk, including chunks processed on resume.
        expected_count = self.point_count(files[0]) * len(files)
        self.assertEqual([self.point_count(path) for path in resumed],
                         [expected_count] * len(files))

    def independent_pipeline(self, resume=False, independent=True, state=None, output=None):
        pipeline = pylasr.write_las(str((output or self.outputs) / "*.laz"))
        if pylasr.has_omp_support():
            pipeline.set_concurrent_files_strategy(2)
        else:
            pipeline.set_sequential_strategy()
        pipeline.set_progress(False)
        pipeline.set_independent_files(independent)
        pipeline.set_checkpoint(str(state or self.state), resume=resume)
        return pipeline

    def write_config(self, pipeline, files, name="pipeline.json"):
        pipeline.set_files(files)
        path = self.root / name
        pipeline.write_json(str(path))
        return path, json.loads(path.read_text())

    def test_independent_files_are_one_chunk_each_and_resume_identically(self):
        # These copies overlap completely: an independent chunk holds its own file only.
        files = self.make_inputs()
        count = self.point_count(files[0])
        first = self.written_files(self.independent_pipeline().execute(files))
        self.assert_same_files(first, [self.outputs / f"tile_{i:02d}.laz"
                                       for i in range(len(files))])
        self.assertEqual([self.point_count(path) for path in first], [count] * len(files))

        # The mode is part of the recorded plan; nothing is sized on the memory.
        manifest = json.loads((self.state / "manifest.json").read_text())
        self.assertIsNone(manifest["auto_chunk"])
        self.assertIs(manifest["plan"]["pipeline"][0]["independent_files"], True)
        chunks = manifest["plan"]["chunks"]
        self.assertEqual([[Path(path).name for path in chunk["main_files"]] for chunk in chunks],
                         [[Path(path).name] for path in files])
        self.assertEqual([chunk["neighbour_files"] for chunk in chunks], [[]] * len(files))
        self.assertEqual([chunk["buffer"] for chunk in chunks], [0] * len(files))

        # A resume plans the same chunks: intact outputs are reused, the missing one recomputed.
        kept = [first[0], first[2]]
        original = self.snapshot(kept, age=True)
        os.remove(first[1])
        resumed = self.written_files(self.independent_pipeline(resume=True).execute(files))
        self.assertEqual(resumed, first)
        self.assertEqual(self.snapshot(kept), original)
        self.assertEqual([self.point_count(path) for path in resumed], [count] * len(files))

        # The other mode plans other chunks: refused before anything is touched.
        os.remove(first[1])
        receipts = sorted(path.name for path in (self.state / "completed").glob("*.json"))
        with self.assertRaisesRegex(ValueError, "inputs, pipeline.*changed"):
            self.independent_pipeline(resume=True, independent=False).execute(files)
        self.assertEqual(self.snapshot(kept), original)
        self.assertFalse(Path(first[1]).exists())
        self.assertEqual(sorted(path.name for path in (self.state / "completed").glob("*.json")),
                         receipts)

        # And so is a resume in independent mode of a job that was not.
        state = self.root / "spatial-checkpoint"
        output = self.root / "spatial-output"
        output.mkdir()
        spatial = self.written_files(
            self.independent_pipeline(independent=False, state=state, output=output).execute(files))
        self.assertEqual([self.point_count(path) for path in spatial], [count * len(files)] * len(files))
        with self.assertRaisesRegex(ValueError, "inputs, pipeline.*changed"):
            self.independent_pipeline(resume=True, state=state, output=output).execute(files)

    def test_independent_files_set_in_json_processing_are_checkpointed(self):
        files = self.make_inputs()
        count = self.point_count(files[0])
        path, config = self.write_config(self.independent_pipeline(), files)
        # A hand-written configuration may set the option in 'processing' only.
        self.assertIs(config["processing"]["independent_files"], True)
        del config["pipeline"][0]["independent_files"]
        path.write_text(json.dumps(config))
        first = self.written_files(pylasr.execute(str(path)))
        self.assertEqual([self.point_count(path) for path in first], [count] * len(files))
        manifest = json.loads((self.state / "manifest.json").read_text())
        self.assertIs(manifest["plan"]["pipeline"][0]["independent_files"], True)

        # 'processing' wins over the catalog stage, as without a checkpoint: this is the other mode.
        config["processing"]["resume"] = True
        config["processing"]["independent_files"] = False
        config["pipeline"][0]["independent_files"] = True
        path.write_text(json.dumps(config))
        with self.assertRaisesRegex(ValueError, "inputs, pipeline.*changed"):
            pylasr.execute(str(path))

        # Set in the catalog stage only, it is the recorded mode.
        del config["processing"]["independent_files"]
        path.write_text(json.dumps(config))
        self.assertEqual(self.written_files(pylasr.execute(str(path))), first)

    def test_independent_files_refusals_come_before_the_checkpoint(self):
        files = self.make_inputs(2)
        refused = [
            (pylasr.keep_latest(res=2.0) + pylasr.write_las(str(self.outputs / "*.laz")),
             "keep_latest compares the acquisitions that share a chunk"),
            (pylasr.reader_polygons(aoi="POLYGON((0 0, 1e7 0, 1e7 1e7, 0 1e7, 0 0))")
             + pylasr.write_las(str(self.outputs / "*.laz")),
             "independent_files cannot be combined with spatial-query readers"),
        ]
        for pipeline, message in refused:
            with self.subTest(message=message):
                pipeline.set_sequential_strategy()
                pipeline.set_independent_files(True)
                pipeline.set_checkpoint(str(self.state))
                with self.assertRaisesRegex(ValueError, message):
                    pipeline.execute(files)
                self.assertFalse(self.state.exists())

        # A buffer or a chunk size given in 'processing' only, as a hand-written configuration can.
        for option in ["buffer", "chunk"]:
            with self.subTest(option=option):
                path, config = self.write_config(self.independent_pipeline(), files, f"{option}.json")
                config["processing"][option] = 1
                path.write_text(json.dumps(config))
                with self.assertRaisesRegex(ValueError, "independent_files requires buffer = 0 and chunk = 0"):
                    pylasr.execute(str(path))
                self.assertFalse(self.state.exists())
        self.assertEqual(list(self.outputs.iterdir()), [])

        # A resume is refused before it takes the lock: the lock file is not even created again.
        first = self.written_files(self.independent_pipeline().execute(files))
        lock = self.state / "lock"
        self.assertTrue(lock.exists())
        lock.unlink()
        manifest = (self.state / "manifest.json").read_bytes()
        pipeline = pylasr.keep_latest(res=2.0) + pylasr.write_las(str(self.outputs / "*.laz"))
        pipeline.set_sequential_strategy()
        pipeline.set_independent_files(True)
        pipeline.set_checkpoint(str(self.state), resume=True)
        with self.assertRaisesRegex(ValueError, "keep_latest compares"):
            pipeline.execute(files)
        self.assertFalse(lock.exists())
        self.assertEqual((self.state / "manifest.json").read_bytes(), manifest)
        self.assertEqual(self.written_files(self.independent_pipeline(resume=True).execute(files)), first)

    def make_empty_input(self, name="empty.las"):
        """The header of a tile without its points: the collection leaves it out with a warning."""
        data = (self.data / "Example.las").read_bytes()
        header = bytearray(data[:struct.unpack_from("<I", data, 96)[0]])
        header[107:131] = bytes(24)
        if header[25] >= 4:
            header[235:375] = bytes(140)
        path = self.inputs / name
        path.write_bytes(bytes(header))
        return str(path)

    def test_an_input_without_a_point_is_left_out_as_without_a_checkpoint(self):
        files = self.make_inputs(2) + [self.make_empty_input()]
        expected = [self.outputs / f"tile_{i:02d}.las" for i in range(2)]
        # The warning is written to the C stream of the process: the run is made in a child
        module = Path(pylasr.__file__).resolve()
        child_code = """
import json, pathlib, sys
sys.path.insert(0, sys.argv[1])
import pylasr
assert pathlib.Path(pylasr.__file__).resolve() == pathlib.Path(sys.argv[2])
sys.path.insert(0, sys.argv[3])
from test_checkpoint import checkpoint_pipeline
pipeline = checkpoint_pipeline(sys.argv[4], sys.argv[5], resume=sys.argv[6] == "1", extension="las")
result = pipeline.execute(json.loads(sys.argv[7]))
print("WRITTEN " + json.dumps([stage["write_las"] for stage in result["data"] if "write_las" in stage]), flush=True)
"""
        for resume in (False, True):
            with self.subTest(resume=resume):
                child = subprocess.run(
                    [sys.executable, "-c", child_code, str(module.parent), str(module),
                     str(Path(__file__).resolve().parent), str(self.outputs), str(self.state),
                     "1" if resume else "0", json.dumps(files)],
                    capture_output=True, text=True, timeout=60,
                )
                diagnostic = child.stdout + child.stderr
                self.assertEqual(child.returncode, 0, diagnostic)
                self.assertEqual(child.stderr.count("empty.las containing 0 point was discarded"), 1, diagnostic)
                written = [line for line in child.stdout.splitlines() if line.startswith("WRITTEN ")]
                self.assertEqual(len(written), 1, diagnostic)
                self.assert_same_files(json.loads(written[0][len("WRITTEN "):])[0], expected)
        self.assertEqual(sorted(path.name for path in self.outputs.iterdir()), ["tile_00.las", "tile_01.las"])
        self.assertEqual(len(list((self.state / "completed").glob("*.json"))), 2)

    def test_an_input_that_cannot_be_read_fails_the_job(self):
        broken = self.inputs / "broken.las"
        broken.write_bytes(bytes(range(1, 51)) * 20)
        files = self.make_inputs(2) + [str(broken)]
        with self.assertRaisesRegex(ValueError, "input cannot be read: .*broken.las"):
            checkpoint_pipeline(self.outputs, self.state, extension="las").execute(files)
        self.assertFalse(self.state.exists())
        self.assertEqual(list(self.outputs.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
