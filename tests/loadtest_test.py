"""Smoke and functional tests for M3.2 streamrelay_loadtest (AC-01 ~ AC-04)."""
import contextlib
import json
import os
import re
import selectors
import signal
import subprocess
import sys
import tempfile
import unittest

SERVER = sys.argv.pop(1)
LOADTEST = sys.argv.pop(1)
HOST = "127.0.0.1"


@contextlib.contextmanager
def run_server(*argv):
    with subprocess.Popen(
        argv,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        bufsize=0,
    ) as proc:
        try:
            yield proc
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)


def wait_origin_ready(proc):
    with selectors.DefaultSelector() as sel:
        sel.register(proc.stdout, selectors.EVENT_READ)
        if not sel.select(timeout=5):
            raise TimeoutError("origin server did not emit READY")
    line = proc.stdout.readline()
    pattern = (
        rb"READY rtmp://" + HOST.replace(".", r"\.").encode() + rb":(\d+) "
        + b"http" + rb"://" + HOST.replace(".", r"\.").encode() + rb":(\d+)\n"
    )
    match = re.fullmatch(pattern, line)
    if not match or int(match[1]) == 0 or int(match[2]) == 0:
        raise AssertionError(f"unexpected READY line: {line!r}")
    return int(match[1]), int(match[2])


class LoadtestSmoke(unittest.TestCase):
    def test_ac01_arg_validation_and_bandwidth_calc(self):
        invalid_cases = [
            ["--unknown"],
            ["--viewers", "0"],
            ["--streams", "0"],
            ["--connect-rate", "0"],
            ["--duration-sec", "0"],
            ["--bitrate-kbps", "0"],
            ["--slow-ratio", "1.5"],
            ["--slow-ratio", "-0.1"],
            ["--slow-rate-kbps", "0"],
            ["--reader-threads", "0"],
        ]
        for args in invalid_cases:
            with self.subTest(args=args):
                res = subprocess.run(
                    [LOADTEST, *args],
                    capture_output=True,
                    text=True,
                    timeout=5,
                )
                self.assertNotEqual(res.returncode, 0)
                self.assertTrue(len(res.stderr.strip()) > 0)

        with tempfile.TemporaryDirectory() as tmpdir:
            json_path = os.path.join(tmpdir, "dry_run.json")
            res = subprocess.run(
                [
                    LOADTEST,
                    "--dry-run",
                    "--streams", "1",
                    "--viewers", "1000",
                    "--bitrate-kbps", "1000",
                    "--connect-rate", "250",
                    "--duration-sec", "20",
                    "--json-out", json_path,
                ],
                capture_output=True,
                text=True,
                timeout=5,
            )
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            with open(json_path, "r", encoding="utf-8") as f:
                data = json.load(f)
            self.assertAlmostEqual(data["theoretical_egress_mbps"], 1000.0, places=3)
            self.assertAlmostEqual(data["theoretical_egress_mbytes_s"], 125.0, places=3)
            self.assertEqual(data["config"]["viewers"], 1000)
            self.assertEqual(data["config"]["streams"], 1)

    def test_ac02_single_stream_multi_viewer(self):
        with run_server(
            SERVER, "--role", "origin", "--port", "0", "--http-port", "0", "--workers", "2"
        ) as srv:
            rtmp_port, http_port = wait_origin_ready(srv)
            with tempfile.TemporaryDirectory() as tmpdir:
                json_path = os.path.join(tmpdir, "single.json")
                res = subprocess.run(
                    [
                        LOADTEST,
                        "--rtmp-host", HOST,
                        "--rtmp-port", str(rtmp_port),
                        "--http-host", HOST,
                        "--http-port", str(http_port),
                        "--streams", "1",
                        "--viewers", "20",
                        "--bitrate-kbps", "500",
                        "--fps", "20",
                        "--gop-sec", "1",
                        "--connect-rate", "100",
                        "--duration-sec", "2",
                        "--reader-threads", "2",
                        "--json-out", json_path,
                    ],
                    capture_output=True,
                    text=True,
                    timeout=15,
                )
                self.assertEqual(res.returncode, 0, msg=f"stdout={res.stdout}\nstderr={res.stderr}")
                with open(json_path, "r", encoding="utf-8") as f:
                    data = json.load(f)
                self.assertAlmostEqual(data["theoretical_egress_mbps"], 10.0, places=2)
                self.assertEqual(data["streams_published"], 1)
                self.assertEqual(data["connections"]["target"], 20)
                self.assertEqual(data["connections"]["steady_active_min"], 20)
                self.assertEqual(data["connections"]["normal_early_disconnects"], 0)
                self.assertEqual(data["latency_ms"]["ttff"]["count"], 20)
                self.assertGreater(data["actual_egress_mbps"], 3.0)
                self.assertGreaterEqual(data["latency_ms"]["ttfb"]["p95"], 0.0)
                self.assertGreaterEqual(data["latency_ms"]["ttff"]["p95"], 0.0)

    def test_ac03_multi_stream_fanout(self):
        with run_server(
            SERVER, "--role", "origin", "--port", "0", "--http-port", "0", "--workers", "2"
        ) as srv:
            rtmp_port, http_port = wait_origin_ready(srv)
            with tempfile.TemporaryDirectory() as tmpdir:
                json_path = os.path.join(tmpdir, "multi.json")
                res = subprocess.run(
                    [
                        LOADTEST,
                        "--rtmp-host", HOST,
                        "--rtmp-port", str(rtmp_port),
                        "--http-host", HOST,
                        "--http-port", str(http_port),
                        "--streams", "4",
                        "--viewers", "16",
                        "--bitrate-kbps", "400",
                        "--fps", "20",
                        "--gop-sec", "1",
                        "--connect-rate", "100",
                        "--duration-sec", "2",
                        "--reader-threads", "2",
                        "--json-out", json_path,
                    ],
                    capture_output=True,
                    text=True,
                    timeout=15,
                )
                self.assertEqual(res.returncode, 0, msg=f"stdout={res.stdout}\nstderr={res.stderr}")
                with open(json_path, "r", encoding="utf-8") as f:
                    data = json.load(f)
                self.assertEqual(data["streams_published"], 4)
                self.assertEqual(data["connections"]["steady_active_min"], 16)
                self.assertEqual(data["connections"]["normal_early_disconnects"], 0)
                self.assertEqual(data["latency_ms"]["ttff"]["count"], 16)
                self.assertGreater(data["actual_egress_mbps"], 2.0)

    def test_ac04_slow_reader_mix_isolation(self):
        with run_server(
            SERVER, "--role", "origin", "--port", "0", "--http-port", "0", "--workers", "2"
        ) as srv:
            rtmp_port, http_port = wait_origin_ready(srv)
            with tempfile.TemporaryDirectory() as tmpdir:
                json_path = os.path.join(tmpdir, "slow.json")
                res = subprocess.run(
                    [
                        LOADTEST,
                        "--rtmp-host", HOST,
                        "--rtmp-port", str(rtmp_port),
                        "--http-host", HOST,
                        "--http-port", str(http_port),
                        "--streams", "1",
                        "--viewers", "20",
                        "--bitrate-kbps", "800",
                        "--fps", "20",
                        "--gop-sec", "1",
                        "--slow-ratio", "0.2",
                        "--slow-rate-kbps", "16",
                        "--connect-rate", "100",
                        "--duration-sec", "2",
                        "--reader-threads", "2",
                        "--json-out", json_path,
                    ],
                    capture_output=True,
                    text=True,
                    timeout=15,
                )
                self.assertEqual(res.returncode, 0, msg=f"stdout={res.stdout}\nstderr={res.stderr}")
                with open(json_path, "r", encoding="utf-8") as f:
                    data = json.load(f)
                self.assertEqual(data["connections"]["normal_target"], 16)
                self.assertEqual(data["connections"]["slow_target"], 4)
                self.assertEqual(data["connections"]["normal_early_disconnects"], 0)
                self.assertEqual(data["latency_ms"]["normal_ttff"]["count"], 16)
                self.assertGreater(data["normal_actual_egress_mbps"], 4.0)


if __name__ == "__main__":
    unittest.main()
