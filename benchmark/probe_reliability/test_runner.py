"""Runner mechanics tests; generated fixture data are never live evidence."""
import json
from pathlib import Path
from types import SimpleNamespace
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


    def test_changed_artifact_or_unconfirmed_tc_cleanup_aborts_future_arms(self):
        baseline = {"worker_sha256": "a"*64, "manager_sha256": "b"*64,
                    "bpf_sha256": {"test.bpf.o": "c"*64}}
        for reason in ("binary_or_bpf_artifacts_changed_during_arm",
                       "owned_tc_cleanup_not_proven_after_arm"):
            with self.subTest(reason=reason), tempfile.TemporaryDirectory() as temp:
                out = Path(temp) / "study"
                opts = SimpleNamespace(out=out, preflight=False)
                changed = dict(baseline)
                arm = blank_arm(1, "adaptive")
                if reason.startswith("binary"):
                    changed["worker_sha256"] = "d"*64
                    arm["valid"] = True
                else:
                    arm["invalid_reasons"] = ["owned_tc_filter_cleanup_unconfirmed"]
                with patch.object(run_probe_ab, "environment", return_value=(baseline, [])), \
                     patch.object(run_probe_ab, "protocol_for", return_value={
                         "order": [["adaptive", "always-on"], ["always-on", "adaptive"]]}), \
                     patch.object(run_probe_ab, "artifact_hashes", side_effect=[(baseline, []), (changed, [])]), \
                     patch.object(run_probe_ab, "run_arm", return_value=(arm, False)) as run:
                    self.assertEqual(run_probe_ab.run_study(opts), 2)
                self.assertEqual(run.call_count, 1)
                data = json.loads((out / "result.json").read_text())
                self.assertFalse(data["complete"])
                self.assertIn(reason, data["preflight_blockers"])
                self.assertEqual(data["arms"][0]["artifact_hashes_before"], baseline)
                self.assertEqual(data["arms"][0]["artifact_hashes_after"], changed)


    def test_failure_codes_keep_only_safe_typed_probe_errno_counts(self):
        arm = blank_arm(1, "adaptive")
        arm["lifecycle"] = [{"probe": "TCP", "event": "attach_failed", "error": -2},
                            {"probe": "TCP", "event": "attach_failed", "error": -2},
                            {"probe": "private-host-name", "event": "attach_failed", "error": -1}]
        arm["observations"] = [{"probe_status": {"SCHEDULER": {
            "requested": True, "attached": True, "snapshot_ok": False, "snapshot_error": -5}}}]
        self.assertEqual(run_probe_ab.failure_code_summary(arm),
                         "SCHEDULER:snapshot:-5:1,TCP:attach:-2:2")


if __name__ == "__main__":
    unittest.main()
