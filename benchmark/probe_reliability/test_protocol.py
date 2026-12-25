import argparse
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from protocol import artifact_hashes, base_environment, parse_args, protocol_for, worker_environment


class ProtocolTests(unittest.TestCase):
    def test_counterbalanced_pairs_and_fixed_intervals(self):
        with patch("protocol.os.sched_getaffinity", return_value={0, 3, 2}):
            opts = argparse.Namespace(seed=4, cpu_workers=2, pairs=3, warmup=10, idle=20, load=30, recovery=45, bpf_dir=Path("/objects"))
            protocol = protocol_for(opts)
            self.assertEqual(protocol["order"][0], protocol["order"][2])
            self.assertEqual(protocol["order"][0], protocol["order"][1][::-1])
            self.assertEqual(protocol["load_cpus"], [0, 2])
            with patch.dict(os.environ, {"KERNSCOPE_NORMAL_INTERVAL_MS": "100000", "DB_PASSWORD": "secret", "HTTPS_PROXY": "proxy"}):
                base = base_environment()
            a = worker_environment(opts, base, "adaptive")
            b = worker_environment(opts, base, "always-on")
            self.assertEqual({key for key in a if a[key] != b[key]}, {"KERNSCOPE_PROBE_MODE"})
            self.assertEqual(a["KERNSCOPE_NORMAL_INTERVAL_MS"], "1000")
            self.assertNotIn("DB_PASSWORD", a)
            self.assertNotIn("HTTPS_PROXY", a)

    def test_missing_artifact_does_not_get_hash(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            worker = root / "worker"
            worker.write_bytes(b"same worker")
            worker.chmod(0o700)
            opts = argparse.Namespace(worker=worker, manager=root / "missing", bpf_dir=root)
            hashes, blockers = artifact_hashes(opts)
            self.assertEqual(len(hashes["worker_sha256"]), 64)
            self.assertIsNone(hashes["manager_sha256"])
            self.assertIn("manager_binary_unavailable", blockers)
            self.assertIn("missing_bpf_object:tcp_diag.bpf.o", blockers)
            self.assertIsNone(hashes["bpf_sha256"]["tcp_diag.bpf.o"])

    def test_reject_excessive_duration_and_missing_lab_ack(self):
        required = ["--worker", "w", "--manager", "m", "--bpf-dir", "b", "--out", "o", "--manager-memory-only"]
        with self.assertRaises(SystemExit):
            parse_args(required)
        with self.assertRaises(SystemExit):
            parse_args(required + ["--lab", "--pairs", "6", "--idle", "120", "--load", "120", "--recovery", "120"])


if __name__ == "__main__":
    unittest.main()
