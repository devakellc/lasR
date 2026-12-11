#!/usr/bin/env python3
"""A chunk must hold its own part of the area of interest, not the points of the other parts.

A tile shared by several parts of an area of interest holds all of their points, and the tile of an
EPT is as coarse as the dataset's own hierarchy: a 40 m plot can sit in a tile that covers kilometres.
Points of the other parts used to be kept in the chunk all the same, so a chunk of a zone of many
scattered plots carried points kilometres away. Every stage sized on the cloud extent (the CSF cloth,
the rasters) then grew with the spread of the zone instead of the size of the plot, which is what made
such a run eat gigabytes and die.
"""

import json
import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from test_utils import read_raster_cells, write_las

try:
    import pylasr

    PYLASR_AVAILABLE = True
except ImportError as e:
    PYLASR_AVAILABLE = False
    IMPORT_ERROR = str(e)

# Two 20 m clusters 1 km apart, 200 points each, and a few points in the ring a windowed stage reaches
# into: RING sits outside the cluster and inside the 5 m window the buffer test asks for
LEFT, RIGHT = 400.0, 1400.0
Y, HALF, POINTS = 500.0, 10.0, 200
BOX = 15.0  # half the side of a part of the area of interest
RING, RING_POINTS = 17.0, 4


def cluster(centre_x, z):
    step = 2 * HALF / POINTS
    return [centre_x - HALF + i * step for i in range(POINTS)], [Y] * POINTS, [z] * POINTS


def ring(xmin, ymin, xmax, ymax):
    return [(xmin, ymin), (xmax, ymin), (xmax, ymax), (xmin, ymax), (xmin, ymin)]


def multipolygon(*boxes):
    parts = ["((" + ", ".join(f"{x} {y}" for x, y in ring(*b)) + "))" for b in boxes]
    return "MULTIPOLYGON(" + ", ".join(parts) + ")"


def write_ept(directory, las_path, npoints):
    """A one tile EPT: the whole cloud in the root node, the coarsest tile there can be.

    A real EPT is no different for a chunk: the tile it reads holds the points of every part of the
    area of interest that falls inside that tile.
    """
    os.makedirs(os.path.join(directory, "ept-data"), exist_ok=True)
    os.makedirs(os.path.join(directory, "ept-hierarchy"), exist_ok=True)
    shutil.copy(las_path, os.path.join(directory, "ept-data", "0-0-0-0.laz"))

    with open(os.path.join(directory, "ept-hierarchy", "0-0-0-0.json"), "w") as fh:
        json.dump({"0-0-0-0": npoints}, fh)

    with open(os.path.join(directory, "ept.json"), "w") as fh:
        json.dump(
            {
                "dataType": "laszip",
                "points": npoints,
                "bounds": [LEFT - 15, Y - 15, 0, RIGHT + 15, Y + 15, 2 * (RIGHT - LEFT)],
                "boundsConforming": [LEFT - HALF, Y - HALF, 100, RIGHT + HALF, Y + HALF, 110],
                "span": 128,
                "srs": {"authority": "EPSG", "horizontal": "3857"},
            },
            fh,
        )
    return os.path.join(directory, "ept.json")


class TestAOIPartsOwnTheirChunks(unittest.TestCase):
    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.tmp = tempfile.mkdtemp()
        self.las = os.path.join(self.tmp, "two_clusters.las")

        left, right = cluster(LEFT, 100.0), cluster(RIGHT, 110.0)
        xs, ys, zs = left[0] + right[0], left[1] + right[1], left[2] + right[2]

        for centre in (LEFT, RIGHT):
            for side in (-1, 1):
                xs += [centre + side * RING] * RING_POINTS
                ys += [Y] * RING_POINTS
                zs += [100.0] * RING_POINTS

        self.npoints = len(xs)
        write_las(self.las, xs, ys, zs)

        self.ept = write_ept(os.path.join(self.tmp, "ept"), self.las, self.npoints)
        self.aoi = multipolygon(
            (LEFT - BOX, Y - BOX, LEFT + BOX, Y + BOX),
            (RIGHT - BOX, Y - BOX, RIGHT + BOX, Y + BOX),
        )

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def chunks(self, pipeline, source):
        """Run *pipeline* and return one (xs, ys) pair per chunk it processed."""
        seen = []

        def collect(data):
            seen.append((data["X"], data["Y"]))
            return None

        pipeline += pylasr.callback(collect)
        pipeline += pylasr.summarise()
        result = pipeline.execute([source])
        self.assertTrue(result["success"], "Pipeline execution failed")
        return seen

    def assert_own_part_only(self, seen, tolerance=1.0):
        self.assertEqual(len(seen), 2, "one chunk per part of the area of interest")
        for xs, ys in seen:
            spread = max(xs.max() - xs.min(), ys.max() - ys.min())
            self.assertLess(
                spread,
                2 * HALF + tolerance,
                f"chunk holds points over {spread:.0f} m: the other part's points leaked into it",
            )
            centre = LEFT if abs(xs.mean() - LEFT) < abs(xs.mean() - RIGHT) else RIGHT
            self.assertLess(abs(xs.mean() - centre), HALF)

    def test_an_ept_tile_does_not_hand_the_other_parts_to_a_chunk(self):
        """The regression: one coarse tile, two parts, each chunk must keep its own cluster"""
        self.assert_own_part_only(self.chunks(pylasr.reader_polygons(aoi=self.aoi), self.ept))

    def test_a_las_file_does_not_hand_the_other_parts_to_a_chunk(self):
        self.assert_own_part_only(self.chunks(pylasr.reader_polygons(aoi=self.aoi), self.las))

    def test_a_buffer_ring_is_still_kept(self):
        """A stage with a window keeps the ring around its part that it asks for, and nothing further"""
        window = 5
        seen = self.chunks(
            pylasr.reader_polygons(aoi=self.aoi) + pylasr.rasterize(res=1, window=window),
            self.ept,
        )
        self.assertEqual(len(seen), 2, "one chunk per part of the area of interest")
        for xs, _ in seen:
            centre = LEFT if abs(xs.mean() - LEFT) < abs(xs.mean() - RIGHT) else RIGHT
            reach = max(abs(xs.min() - centre), abs(xs.max() - centre))
            self.assertGreater(reach, BOX, "the ring the window asks for is missing")
            self.assertLessEqual(reach, BOX + window, "the chunk reaches past the ring")


class TestSummaryOfAChunkWithoutPoints(unittest.TestCase):
    """A chunk in which summarise() has no point to count still makes its row of metrics.

    The bounding box of a part of the area of interest can hold points when the part itself holds
    none. Its row has a count of zero and missing values, which reach Python as None, whether the
    reader dropped the points (no buffer) or kept them as buffer points (the summary skips them).
    """

    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.tmp = tempfile.mkdtemp()
        self.las = os.path.join(self.tmp, "three_clusters.las")

        # Three clusters of three points, and two points that pad the extent around the parts
        xs = [4.0, 5.0, 6.0, 104.0, 105.0, 106.0, 204.0, 205.0, 206.0, -20.0, 230.0]
        ys = [4.0, 5.0, 6.0] * 3 + [-20.0, 30.0]
        zs = [0.0, 1.0, 2.0, 10.0, 12.0, 14.0, 20.0, 22.0, 24.0, 100.0, 100.0]
        write_las(self.las, xs, ys, zs)

        # The L-shaped part in the middle is 2 to 4 m away from the points its bounding box holds
        self.aoi = (
            "MULTIPOLYGON(((200 0, 210 0, 210 10, 200 10, 200 0)), "
            "((100 0, 110 0, 110 2, 102 2, 102 10, 100 10, 100 0)), "
            "((0 0, 10 0, 10 10, 0 10, 0 0)))"
        )

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def summary(self, buffer):
        pipeline = pylasr.reader_polygons(aoi=self.aoi)
        pipeline += pylasr.summarise(metrics=["z_max", "z_mean", "count"])
        pipeline.set_buffer(buffer)
        result = pipeline.execute([self.las])
        self.assertTrue(result["success"], "Pipeline execution failed")
        return next(e["summary"] for e in result["data"] if "summary" in e)

    def assert_row_of_missing_values(self, summary):
        self.assertEqual(summary["metrics"]["count"], [3.0, 0.0, 3.0])
        self.assertEqual(summary["metrics"]["z_max"], [24.0, None, 2.0])
        self.assertEqual(summary["metrics"]["z_mean"], [22.0, None, 1.0])
        self.assertEqual(summary["npoints"], 6)
        # The empty chunk counts in the area like the two others: three boxes of 100 m2
        self.assertAlmostEqual(summary["area"], 300.0)
        self.assertAlmostEqual(summary["density"], 6 / 300.0)

    def test_a_chunk_read_empty_makes_a_row_of_missing_values(self):
        self.assert_row_of_missing_values(self.summary(buffer=0.0))

    def test_a_chunk_of_buffer_points_makes_a_row_of_missing_values(self):
        self.assert_row_of_missing_values(self.summary(buffer=5.0))


# The four tile EPT of the R package: under concurrent files it is read as four octree cells
EPT_FOUR_TILES = os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", "inst", "extdata", "ept-test-multi", "ept.json"
)


class TestTheCellsOfAnEPTAreNotChunks(unittest.TestCase):
    """An EPT endpoint is cut into cells to be read by several threads. They are not the chunks the
    user asked for: a stage that reports one result per chunk must not report one per cell."""

    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")
        if not os.path.exists(EPT_FOUR_TILES):
            self.skipTest("the EPT fixture of the R package is not available")
        if not pylasr.has_omp_support():
            self.skipTest("pylasr was built without OpenMP")

    def summary(self, concurrent_files, **kwargs):
        pipeline = pylasr.Pipeline()
        pipeline += pylasr.summarise(**kwargs)
        if concurrent_files > 1:
            pipeline.set_concurrent_files_strategy(concurrent_files)
        else:
            pipeline.set_sequential_strategy()
        result = pipeline.execute([EPT_FOUR_TILES])
        self.assertTrue(result["success"], "Pipeline execution failed")
        stages = {}
        for item in result["data"]:
            stages.update(item)
        return stages["summary"]

    def test_metrics_are_one_row_per_chunk_asked_for(self):
        sequential = self.summary(1, metrics=["count", "z_max"])
        concurrent = self.summary(4, metrics=["count", "z_max"])
        self.assertEqual(len(sequential["metrics"]["count"]), 1)
        self.assertEqual(concurrent["metrics"], sequential["metrics"])
        self.assertEqual(concurrent["npoints"], sequential["npoints"])

    def test_counts_and_area_do_not_depend_on_the_cells(self):
        sequential = self.summary(1)
        concurrent = self.summary(4)
        for field in ("npoints", "npoints_per_return", "npoints_per_class", "z_histogram", "area", "density"):
            self.assertEqual(concurrent[field], sequential[field], field)

    def chm_without_noise(self, concurrent_files, directory, buffer):
        """The cells of a 1 m canopy height model made once the isolated points are deleted"""
        path = os.path.join(directory, f"chm_{concurrent_files}.tif")
        pipeline = pylasr.Pipeline()
        pipeline += pylasr.classify_with_ipf(1.0, 0)
        pipeline += pylasr.delete_points(["Classification == 18"])
        pipeline += pylasr.rasterize(1.0, 1.0, ["max"], ofile=path)
        if buffer > 0:
            pipeline.set_buffer(buffer)
        if concurrent_files > 1:
            pipeline.set_concurrent_files_strategy(concurrent_files)
        else:
            pipeline.set_sequential_strategy()
        self.assertTrue(pipeline.execute([EPT_FOUR_TILES])["success"], "Pipeline execution failed")
        return read_raster_cells(path)

    def test_a_noise_filter_before_a_raster_does_not_depend_on_the_cells(self):
        """The buffers of chained stages add up. A cell writes the pixels up to 1 m beyond its edge,
        from points that need their neighbours 1 m further. With the largest buffer of the two the
        points on the outer edge of a cell were deleted for want of neighbours, and the pixels along
        the seams depended on the cell written last. The endpoint is cut only with the 2 m of the chain.

        Which cell is written last is up to the scheduling: the wrong pixels showed in two runs out of
        three, hence the repetitions. The R tests run the cells in both orders instead."""
        if shutil.which("gdal_translate") is None:
            self.skipTest("gdal_translate is needed to read the rasters")
        directory = tempfile.mkdtemp()
        try:
            for buffer in (0.0, 2.0):
                sequential = self.chm_without_noise(1, directory, buffer)
                for _ in range(10):
                    self.assertEqual(self.chm_without_noise(4, directory, buffer), sequential, f"buffer {buffer}")
        finally:
            shutil.rmtree(directory)


if __name__ == "__main__":
    unittest.main()
