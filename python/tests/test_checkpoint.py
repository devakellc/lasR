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


if __name__ == "__main__":
    unittest.main()
