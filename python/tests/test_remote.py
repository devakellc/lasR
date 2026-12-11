"""Remote reads (http, EPT) through a local HTTP server.

unittest test cases, so that run_tests.py runs them; pytest collects them as well.
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest

# Add parent directory to path for pylasr import
sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

try:
    import pylasr
    PYLASR_AVAILABLE = True
except ImportError:
    PYLASR_AVAILABLE = False


def get_test_data_dir():
    """Find the inst/extdata directory with test COPC files."""
    base = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    return os.path.join(base, "inst", "extdata")


# The HTTP server, run in a subprocess. It binds a free port itself and prints it once it listens.
# HTTPServer.server_bind() resolves the name of the host (socket.getfqdn()) after bind() and before
# listen(): a reverse DNS lookup that can take tens of seconds on a CI runner, while macOS drops,
# rather than refuses, the connections to a socket that is bound but not listening. The access log
# goes to stderr, and so does the stack of the server if it is not up within 20 s.
SERVER = r"""
import faulthandler, functools, http.server, socketserver, sys
faulthandler.dump_traceback_later(20)
class Server(http.server.ThreadingHTTPServer):
    def server_bind(self):
        socketserver.TCPServer.server_bind(self)
        self.server_name, self.server_port = self.server_address[:2]
handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=sys.argv[1])
with Server(("127.0.0.1", 0), handler) as httpd:
    faulthandler.cancel_dump_traceback_later()
    print(httpd.server_address[1], flush=True)
    httpd.serve_forever()
"""
SERVER_TIMEOUT = 60


def _get_npoints(result):
    """Extract npoints from a pipeline execute() result dict."""
    assert result["success"], f"Pipeline failed: {result.get('message', '')}"
    all_stages = {}
    for item in result["data"]:
        all_stages.update(item)
    return all_stages["summary"]["npoints"]


class RemoteTestCase(unittest.TestCase):
    """Serves a temporary folder with a local HTTP server in a subprocess (GDAL would block the
    GIL of a server thread). The access log of the server tells which files were fetched."""

    @classmethod
    def setUpClass(cls):
        if not PYLASR_AVAILABLE:
            raise unittest.SkipTest("pylasr not available")

        data_dir = get_test_data_dir()
        cls.tmp = tempfile.mkdtemp()
        cls.root = os.path.join(cls.tmp, "www")
        os.makedirs(cls.root)
        for f in ("example.copc.laz", "Example.laz"):
            shutil.copy(os.path.join(data_dir, f), cls.root)
        shutil.copytree(os.path.join(data_dir, "ept-test-multi"), os.path.join(cls.root, "ept"))

        # An EPT dataset whose tiles cannot be read, and whose hierarchy has a second page: a
        # reader that tried every tile would fetch that page too
        broken = os.path.join(cls.root, "ept-broken")
        shutil.copytree(os.path.join(data_dir, "ept-test-multi"), broken)
        for f in os.listdir(os.path.join(broken, "ept-data")):
            with open(os.path.join(broken, "ept-data", f), "wb") as out:
                out.write(b"this is not a LAZ file\n" * 100)
        with open(os.path.join(broken, "ept-hierarchy", "0-0-0-0.json"), "w") as out:
            json.dump({"1-0-0-0": 18806, "1-1-0-0": -1}, out)
        with open(os.path.join(broken, "ept-hierarchy", "1-1-0-0.json"), "w") as out:
            json.dump({"1-1-0-0": 20250}, out)

        cls.log_path = os.path.join(cls.tmp, "access.log")
        cls.log = open(cls.log_path, "w")
        cls.proc = subprocess.Popen(
            [sys.executable, "-c", SERVER, cls.root],
            stdout=subprocess.PIPE,
            stderr=cls.log,
            text=True,
        )

        # The first line the server prints is its port, once it listens. A thread reads it so that
        # the wait is bounded on every platform
        line = []
        reader = threading.Thread(target=lambda: line.append(cls.proc.stdout.readline()), daemon=True)
        start = time.monotonic()
        reader.start()
        reader.join(SERVER_TIMEOUT)
        port = line[0].strip() if line else ""
        if not port.isdigit():
            waited = time.monotonic() - start
            code = cls.proc.poll()
            state = f"exited with code {code}" if code is not None else "was still running and was stopped"
            cls.tearDownClass(keep_files=True)
            with open(cls.log_path) as f:
                stderr = f.read()
            shutil.rmtree(cls.tmp, ignore_errors=True)
            raise RuntimeError(
                f"HTTP server subprocess did not report a listening port within {waited:.1f} s: it "
                f"{state}. Its output: {port!r}. Its stderr:\n{stderr}")
        cls.url = f"http://127.0.0.1:{port}"

    @classmethod
    def tearDownClass(cls, keep_files=False):
        if getattr(cls, "proc", None) is not None:
            cls.proc.terminate()
            try:
                cls.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                cls.proc.kill()
                cls.proc.wait(timeout=5)
            cls.proc.stdout.close()
            cls.proc = None
        if getattr(cls, "log", None) is not None:
            cls.log.close()
            cls.log = None
        if not keep_files:
            shutil.rmtree(cls.tmp, ignore_errors=True)

    def fetched(self):
        with open(self.log_path) as f:
            return f.read()

    def local(self, name):
        return os.path.join(self.root, name)


class TestRemoteRead(RemoteTestCase):
    def test_remote_copc_read(self):
        """Test that remote COPC reading matches local reading."""
        pipeline = pylasr.reader_coverage() + pylasr.summarise()
        ans_local = pipeline.execute([self.local("example.copc.laz")])
        ans_remote = pipeline.execute([f"{self.url}/example.copc.laz"])
        self.assertEqual(_get_npoints(ans_remote), _get_npoints(ans_local))

    def test_remote_copc_depth(self):
        """Test that depth works with remote files."""
        pipeline = pylasr.reader_coverage(depth=0) + pylasr.summarise()
        ans_local = pipeline.execute([self.local("example.copc.laz")])
        ans_remote = pipeline.execute([f"{self.url}/example.copc.laz"])
        self.assertEqual(_get_npoints(ans_remote), _get_npoints(ans_local))

    def test_remote_laz_read(self):
        pipeline = pylasr.reader_coverage() + pylasr.summarise()
        ans_local = pipeline.execute([self.local("Example.laz")])
        ans_remote = pipeline.execute([f"{self.url}/Example.laz"])
        self.assertEqual(_get_npoints(ans_remote), _get_npoints(ans_local))

    def test_remote_ept_read(self):
        pipeline = pylasr.reader_coverage() + pylasr.summarise()
        ans_local = pipeline.execute([self.local(os.path.join("ept", "ept.json"))])
        ans_remote = pipeline.execute([f"{self.url}/ept/ept.json"])
        self.assertGreater(_get_npoints(ans_local), 73000)
        self.assertEqual(_get_npoints(ans_remote), _get_npoints(ans_local))

    def test_remote_files_with_a_query_string(self):
        # A signed URL: the format is in the path, before the query string
        pipeline = pylasr.reader_coverage() + pylasr.summarise()
        for name in ("Example.laz", "example.copc.laz"):
            ans_local = pipeline.execute([self.local(name)])
            ans_remote = pipeline.execute([f"{self.url}/{name}?token=abc&sig=x.laz1"])
            self.assertEqual(_get_npoints(ans_remote), _get_npoints(ans_local))

    def test_remote_ept_with_a_query_string(self):
        # The reader appends the query string of a signed endpoint to the path of every tile
        pipeline = pylasr.reader_coverage() + pylasr.summarise()
        ans_local = pipeline.execute([self.local(os.path.join("ept", "ept.json"))])
        ans = pipeline.execute([f"{self.url}/ept/ept.json?token=abc"])
        self.assertEqual(_get_npoints(ans), _get_npoints(ans_local))
        self.assertIn("/ept/ept-data/1-0-0-0.laz?token=abc", self.fetched())

    def test_unreadable_ept_tile_is_an_error_without_a_crawl(self):
        # The first tile cannot be read: that is the error, and no other page of the hierarchy is fetched
        pipeline = pylasr.reader_coverage() + pylasr.summarise()
        with self.assertRaisesRegex(ValueError, r"cannot read the tile \S*/ept-broken/ept-data/1-0-0-0\.laz"):
            pipeline.execute([f"{self.url}/ept-broken/ept.json"])
        self.assertIn("/ept-broken/ept-hierarchy/0-0-0-0.json", self.fetched())
        self.assertNotIn("/ept-broken/ept-hierarchy/1-1-0-0.json", self.fetched())


@unittest.skipIf(
    os.environ.get("CI") == "true" or os.environ.get("CRAN") == "true",
    "Skip public endpoint tests in CI/CRAN",
)
class TestPublicEndpoint(unittest.TestCase):
    def test_public_copc_endpoint(self):
        """Test against a real public COPC endpoint."""
        if not PYLASR_AVAILABLE:
            self.skipTest("pylasr not available")
        url = "https://s3.amazonaws.com/hobu-lidar/autzen-classified.copc.laz"
        pipeline = pylasr.reader_coverage(depth=0) + pylasr.summarise()
        ans = pipeline.execute([url])
        self.assertGreater(_get_npoints(ans), 0)


if __name__ == "__main__":
    unittest.main()
