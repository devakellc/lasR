#!/usr/bin/env python3
"""A circular query keeps its centre and its radius where it reaches past the files.

The bounds of a chunk are clamped to the extent of the files. A circle rebuilt from the clamped
bounds is a smaller one centred elsewhere, so the points of the requested circle it left out were
taken for buffer points: summarise() did not count them and write_las() dropped them as soon as a
buffer was asked for.
"""

import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from test_utils import write_las

try:
    import pylasr

    PYLASR_AVAILABLE = True
except ImportError as e:
    PYLASR_AVAILABLE = False
    IMPORT_ERROR = str(e)

# A 21 x 17 m grid with a point every metre, shifted so that no point sits on the edge of a circle
XS = [i + 0.25 for i in range(21)]
YS = [j + 0.75 for j in range(17)]

# Across the left edge, centred outside the grid, across the top right corner, around the whole grid
CIRCLES = [(0.0, 4.0, 9.0), (-3.0, 8.0, 7.0), (18.0, 15.0, 6.0), (10.0, 8.0, 1000.0)]
BUFFERS = [0.0, 3.0]


class TestCircularQueriesAtTheEdge(unittest.TestCase):
    def setUp(self):
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")

        self.tmp = tempfile.mkdtemp()
        self.las = os.path.join(self.tmp, "grid.las")
        self.points = [(x, y) for x in XS for y in YS]
        write_las(
            self.las,
            [x for x, _ in self.points],
            [y for _, y in self.points],
            [x + y for x, y in self.points],
        )

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def expected(self, xc, yc, r):
        return sum((x - xc) ** 2 + (y - yc) ** 2 <= r * r for x, y in self.points)

    def run_pipeline(self, pipeline, source, buffer=0.0):
        pipeline.set_buffer(buffer)
        pipeline.set_progress(False)
        result = pipeline.execute([source])
        self.assertTrue(result["success"], f"Pipeline failed: {result.get('message', '')}")
        stages = {}
        for item in result["data"]:
            stages.update(item)
        return stages

    def test_the_circles_cross_the_edge_of_the_file(self):
        """The cases are worth something only if the circles are cut by the extent of the file"""
        for xc, yc, r in CIRCLES:
            inside = self.expected(xc, yc, r)
            self.assertGreater(inside, 0)
            self.assertTrue(xc - r < XS[0] or xc + r > XS[-1] or yc - r < YS[0] or yc + r > YS[-1])

    def test_summarise_counts_the_points_of_the_requested_circle(self):
        for xc, yc, r in CIRCLES:
            for buffer in BUFFERS:
                with self.subTest(circle=(xc, yc, r), buffer=buffer):
                    pipeline = pylasr.reader_circles([xc], [yc], [r]) + pylasr.summarise()
                    stages = self.run_pipeline(pipeline, self.las, buffer)
                    self.assertEqual(stages["summary"]["npoints"], self.expected(xc, yc, r))

    def test_write_las_writes_the_points_of_the_requested_circle(self):
        for n, (xc, yc, r) in enumerate(CIRCLES):
            for buffer in BUFFERS:
                with self.subTest(circle=(xc, yc, r), buffer=buffer):
                    out = os.path.join(self.tmp, f"circle_{n}_{int(buffer)}.las")
                    pipeline = pylasr.reader_circles([xc], [yc], [r]) + pylasr.write_las(out)
                    self.run_pipeline(pipeline, self.las, buffer)

                    stages = self.run_pipeline(pylasr.reader_coverage() + pylasr.summarise(), out)
                    self.assertEqual(stages["summary"]["npoints"], self.expected(xc, yc, r))


if __name__ == "__main__":
    unittest.main()
