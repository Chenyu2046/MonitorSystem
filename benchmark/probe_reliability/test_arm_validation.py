"""Synthetic negative controls; not evidence of kernel attachment or savings."""
import copy
import unittest

from arm_validation import reasons
from worker_logs import STANDARD_PROBES


def fixture(mode="adaptive"):
    protocol = {"sample_interval_s": 1, "cpu_workers": 1, "phase_seconds": {"idle": 3, "load": 3, "recovery": 3}}
    arm = {"mode": mode, "startup": {"schema_version": 1, "probe_mode": mode, "stack_profiling_enabled": False,
            "ebpf_compiled": True, "normal_interval_ms": 1000, "suspect_interval_ms": 1000,
            "diagnostic_interval_ms": 1000, "profiling_duration_sec": 15,
            "profiling_sample_hz": 49, "cooldown_sec": 10}, "startup_records": 1,
           "tc_cleanup": [{"phase": "shutdown", "status": "clean", "remaining": 0}],
           "worker_exit_code": 0, "manager_exit_code": 0, "manager_ready": True,
           "phase_boundaries_s": {}, "samples": [], "observations": [], "rpc": [],
           "lifecycle": [], "workload_exit_codes": [0]}
    seq = 0
    for offset, phase in enumerate(("idle", "load", "recovery")):
        start = offset * 4 + 1
        arm["phase_boundaries_s"][phase] = [start, start + 3]
        for i in range(3):
            seq += 1
            probes = list(STANDARD_PROBES) if mode == "always-on" else list(STANDARD_PROBES[:2]) if phase == "load" else []
            arm["samples"].append({"phase": phase, "elapsed_s": start + i + 1, "window_s": 1,
                                   "workload_alive": phase == "load", "workload_cpu_percent_one_core": 98 if phase == "load" else 0})
            arm["observations"].append({"phase": phase, "elapsed_s": start + i + .1, "sample_sequence": seq,
                                        "state": "SUSPECT" if phase == "load" else "NORMAL", "requested": probes,
                                        "attached": probes, "probe_snapshot_ok": probes, "failed": [],
                                        "ready": True, "snapshot_ok": True})
            arm["rpc"].append({"phase": phase, "elapsed_s": start + i + .2, "sample_sequence": seq, "success": True})
    for probe in (STANDARD_PROBES if mode == "always-on" else STANDARD_PROBES[:2]):
        arm["lifecycle"].append({"phase": "warmup" if mode == "always-on" else "load", "probe": probe, "event": "attached", "error": 0, "mode": mode})
        if mode == "adaptive":
            arm["lifecycle"].append({"phase": "recovery", "probe": probe, "event": "detached", "error": 0, "mode": mode})
    return arm, protocol


class ValidationTests(unittest.TestCase):
    def test_valid_fixture_both_modes(self):
        for mode in ("adaptive", "always-on"):
            self.assertEqual(reasons(*fixture(mode)), [])

    def test_missing_attach_or_snapshot_is_not_savings(self):
        arm, protocol = fixture("always-on")
        arm["observations"][0]["probe_snapshot_ok"] = []
        self.assertIn("idle:probe_attachment_or_snapshot_unconfirmed", reasons(arm, protocol))
        arm, protocol = fixture()
        arm["lifecycle"] = []
        self.assertIn("missing_successful_attach_lifecycle_event", reasons(arm, protocol))

    def test_wrong_mode_or_failed_ack(self):
        arm, protocol = fixture()
        arm["startup"]["probe_mode"] = "always-on"
        arm["rpc"][0]["success"] = False
        self.assertIn("worker_startup_contract_unconfirmed", reasons(arm, protocol))
        self.assertIn("idle:insufficient_successful_manager_rpc", reasons(arm, protocol))

    def test_overlapping_windows_and_idle_not_normal(self):
        arm, protocol = fixture()
        arm["samples"][1]["elapsed_s"] = arm["samples"][0]["elapsed_s"]
        arm["observations"][0]["state"] = "SUSPECT"
        result = reasons(arm, protocol)
        self.assertIn("idle:invalid_or_overlapping_process_window", result)
        self.assertIn("adaptive_idle_not_normal", result)

    def test_reject_dead_workload_no_recovery_and_duplicate_sequences(self):
        arm, protocol = fixture()
        arm["samples"][3]["workload_alive"] = False
        arm["observations"][-1]["state"] = "SUSPECT"
        arm["observations"][1]["sample_sequence"] = arm["observations"][0]["sample_sequence"]
        result = reasons(arm, protocol)
        self.assertIn("load:owned_cpu_workload_unconfirmed", result)
        self.assertIn("adaptive_recovery_not_normal", result)
        self.assertIn("nonmonotonic_worker_sample_sequence", result)

    def test_always_on_redundant_attach_is_invalidated(self):
        arm, protocol = fixture("always-on")
        item = copy.deepcopy(arm["lifecycle"][0])
        item["phase"] = "load"
        arm["lifecycle"].append(item)
        self.assertIn("always_on_attachment_not_retained", reasons(arm, protocol))


    def test_missing_or_uncertain_tc_cleanup_invalidates_arm(self):
        for events in ([], [{"phase": "shutdown", "status": "unresolved", "remaining": 1}],
                       [{"phase": "recovery", "status": "clean", "remaining": 0}]):
            with self.subTest(events=events):
                arm, protocol = fixture()
                arm["tc_cleanup"] = events
                self.assertIn("owned_tc_filter_cleanup_unconfirmed", reasons(arm, protocol))


    def test_sparse_observations_or_acks_are_not_good_cpu_comparison(self):
        arm, protocol = fixture()
        arm["observations"].pop(0)
        self.assertIn("idle:insufficient_worker_observations", reasons(arm, protocol))
        self.assertIn("idle:insufficient_successful_manager_rpc", reasons(arm, protocol))


if __name__ == "__main__":
    unittest.main()
