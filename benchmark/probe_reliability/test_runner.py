"""Runner mechanics tests; generated fixture data are never live evidence."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import run_probe_ab
from run_probe_ab import add_log_evidence, blank_arm, phase_for, write_checkpoint


class RunnerTests(unittest.TestCase):
    def test_phase_gaps_and_half_open_boundaries(self):
        boundaries = {"warmup": [0, 3], "idle": [3, 5], "load": [7, 9], "recovery": [10, 12]}
        self.assertEqual(phase_for(0, boundaries), "warmup")
        self.assertEqual(phase_for(3, boundaries), "idle")
        self.assertEqual(phase_for(5, boundaries), "transition")
        self.assertEqual(phase_for(7, boundaries), "load")
        self.assertEqual(phase_for(9.9, boundaries), "transition")
        self.assertEqual(phase_for(12, boundaries), "shutdown")

    def test_monotonic_record_routing_and_startup_record_count(self):
        arm = blank_arm(1, "adaptive")
        arm["phase_boundaries_s"] = {"warmup": [0, 3], "idle": [3, 5], "load": [7, 9], "recovery": [10, 12]}
        origin = 100_000_000_000
        records = [("startup", origin + 1, {"probe_mode": "adaptive"}),
                   ("observation", origin + 4_000_000_000, {"sample_sequence": 1}),
                   ("rpc", origin + 4_100_000_000, {"sample_sequence": 1, "success": True}),
                   ("lifecycle", origin + 6_000_000_000, {"event": "attached"}),
                   ("rpc", origin - 1, {"sample_sequence": 99, "success": True})]
        add_log_evidence(arm, records, origin)
        self.assertEqual(arm["startup_records"], 1)
        self.assertEqual(arm["observations"][0]["phase"], "idle")
        self.assertEqual(arm["rpc"][0]["phase"], "idle")
        self.assertEqual(arm["lifecycle"][0]["phase"], "transition")
        self.assertEqual(arm["log_parse_errors"], 1)

    def test_signal_only_requests_cancellation_then_wait_loop_observes(self):
        with patch.object(run_probe_ab, "stop_requested", False):
            run_probe_ab.request_stop(None, None)  # Never unwinds cleanup.
            self.assertTrue(run_probe_ab.stop_requested)
            with self.assertRaises(run_probe_ab.InterruptedRun):
                run_probe_ab.sleep_until(0)
            # A second signal does not interrupt child cleanup.
            run_probe_ab.request_stop(None, None)

    def test_checkpoint_atomic_replacement_and_no_raw_log(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            write_checkpoint(out, {"complete": False})
            write_checkpoint(out, {"complete": True})
            self.assertEqual(json.loads((out / "result.json").read_text()), {"complete": True})
            self.assertEqual((out / "result.json").stat().st_mode & 0o777, 0o600)
            self.assertFalse((out / "result.json.tmp").exists())


if __name__ == "__main__":
    unittest.main()
