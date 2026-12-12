import argparse
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import workload


class TestWorkload(unittest.TestCase):
    def test_peer_guard(self):
        self.assertEqual(workload.private_ipv4("192.168.1.55"), "192.168.1.55")
        for target in ("127.0.0.1", "203.0.113.9", "169.254.169.254",
                       "100.64.0.1", "example.org", "fd00::1"):
            with self.subTest(target=target), self.assertRaises(argparse.ArgumentTypeError):
                workload.private_ipv4(target)

    def test_proc_stat_comm(self):
        with tempfile.TemporaryDirectory() as tmp:
            stat = Path(tmp) / "3" / "stat"
            stat.parent.mkdir()
            fields = ["S", *map(str, range(1, 22))]
            stat.write_text("3 (with ) spaces) " + " ".join(fields))
            with mock.patch.object(workload, "PROC", Path(tmp)):
                self.assertEqual(workload.process_snapshot(3), (19, 23, 21))

    def test_scope_boundaries(self):
        args = workload.parse_args(["--lab", "--worker-pid", str(os.getpid()),
                                    "--mode", "adaptive", "--out", "/tmp/not-used",
                                    "--scenario", "network", "--iperf-peer", "10.22.1.9"])
        argv = workload.fault_command(args)
        self.assertEqual(argv, ["iperf3", "-c", "10.22.1.9", "-p", "5201",
                                "-t", "60", "-b", "50M", "-J"])
        args.scenario = "memory"
        with mock.patch.object(workload, "available_mib", return_value=600):
            with self.assertRaisesRegex(ValueError, "conservative budget"):
                workload.fault_command(args)
        args.scenario = "disk"
        with self.assertRaisesRegex(ValueError, "regular scratch file"):
            workload.fault_command(args, Path("/dev/null"))
        with tempfile.TemporaryDirectory() as td:
            file = Path(td) / "owned.bin"
            file.touch()
            self.assertIn("--filename=owned.bin", workload.fault_command(args, file))

    def test_nearest_rank(self):
        self.assertEqual(workload.nearest_p95(range(1, 21)), 19)
        self.assertEqual(workload.nearest_p95([2.0]), 2.0)

    @unittest.skipUnless(sys.platform == "linux", "Linux /proc only")
    def test_normal_cli(self):
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "idle"
            result = subprocess.run([
                sys.executable, str(Path(workload.__file__)), "--lab",
                "--worker-pid", str(os.getpid()), "--out", str(out),
                "--scenario", "normal", "--mode", "adaptive",
                "--baseline", "1", "--fault", "1", "--recovery", "1",
            ], check=True, capture_output=True, text=True, timeout=15)
            self.assertIn("Completed normal/adaptive", result.stdout)
            with (out / "worker.csv").open() as source:
                rows = list(csv.DictReader(source))
            self.assertEqual([r["phase"] for r in rows], ["baseline", "control", "recovery"])
            self.assertTrue(all(float(r["rss_mib"]) > 0 for r in rows))
            meta = json.loads((out/"metadata.json").read_text())
            self.assertTrue(meta["complete"])
            self.assertEqual(meta["fault_argv"], [])
            self.assertEqual(len(meta["phase_events"]), 6)


if __name__ == "__main__":
    unittest.main()
