import copy
import json
import random
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import report


def empty_study():
    # Schema-only fixture, not performance evidence. No arm is marked complete.
    return {
        "schema_version": 1,
        "evidence_kind": "live_worker_probe_ab",
        "measurement_source": "procfs",
        "complete": False,
        "protocol": {"pairs": 2, "seed": 1,
                     "phase_seconds": {"warmup": 5, "idle": 10,
                                       "load": 10, "recovery": 20},
                     "sample_interval_s": 1, "cpu_workers": 1, "load_cpus": [0],
                     "cooldown_sec": 10, "minimum_load_cpu_percent_per_worker": 50,
                     "maximum_paired_load_cpu_difference_per_worker": 20,
                     "order": [list(random.Random(1).sample(report.MODES, 2)),
                               list(reversed(random.Random(1).sample(report.MODES, 2)))]},
        "environment": {"kernel": "fixture-kernel", "arch": "fixture-arch",
                        "logical_cpus": 4, "affinity_cpus": 2,
                        "clock_ticks": 100, "page_size": 4096,
                        "worker_sha256": "a" * 64,
                        "manager_sha256": "b" * 64,
                        "bpf_sha256": {}},
        "arms": [],
    }


class SchemaTests(unittest.TestCase):
    def test_valid_header(self):
        data = empty_study()
        self.assertIs(report.validate_header(data), data)

    def test_rejects_non_live_kind(self):
        data = empty_study()
        data["evidence_kind"] = "simulation"
        with self.assertRaises(report.EvidenceError):
            report.validate_header(data)

    def test_rejects_invalid_order_and_counts(self):
        for order in ([["adaptive", "adaptive"], ["always-on", "adaptive"]],
                      [["adaptive", "always-on"]]):
            with self.subTest(order=order):
                data = empty_study()
                data["protocol"]["order"] = order
                with self.assertRaises(report.EvidenceError):
                    report.validate_header(data)

    def test_rejects_invalid_phase_and_worker_configuration(self):
        edits = [
            ("protocol", "sample_interval_s", 10),
            ("protocol", "phase_seconds", {"idle": 10}),
            ("protocol", "pairs", True),
            ("protocol", "cpu_workers", 3),
            ("environment", "affinity_cpus", 6),
            ("environment", "clock_ticks", 0),
            ("environment", "worker_sha256", "not-a-digest"),
        ]
        for section, key, value in edits:
            with self.subTest(section=section, key=key):
                data = empty_study()
                data[section][key] = value
                with self.assertRaises(report.EvidenceError):
                    report.validate_header(data)

    def test_duplicate_and_nonfinite_json_rejected(self):
        for text in ('{"a":1,"a":2}', '{"a":NaN}', '{"a":Infinity}',
                     '{"a":-Infinity}', '{"x":'):
            with self.subTest(text=text), tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / "input.json"
                path.write_text(text, encoding="utf-8")
                with self.assertRaises(report.EvidenceError):
                    report.load_evidence(path)


def sample_arm():
    """Synthetic schema fixture; deliberately labelled only as a unit-test helper."""
    boundaries = {"warmup": [0, 5], "idle": [5, 15], "load": [15, 25],
                  "recovery": [25, 45]}
    return {"pair": 1, "mode": "adaptive", "valid": True,
            "invalid_reasons": [], "measurement_source": "procfs",
            "phase_boundaries_s": boundaries,
            "samples": [{"phase": phase, "elapsed_s": elapsed,
                         "window_s": 1, "cpu_percent_one_core": 1.0,
                         "cpu_delta_ticks": 1, "rss_pages": 1024,
                         "rss_mib": 4.0, "workload_alive": phase == "load",
                         "workload_cpu_percent_one_core": 90.0 if phase == "load" else 0.0,
                         "workload_windows": [{"cpu_delta_ticks": 90, "window_s": 1,
                                              "cpu": 0, "elapsed_s": elapsed}]
                            if phase == "load" else []}
                        for phase in report.MEASURED_PHASES
                        for elapsed in range(boundaries[phase][0] + 1,
                                             boundaries[phase][1] + 1)]}


class OrderAndSampleTests(unittest.TestCase):
    def setUp(self):
        self.study = empty_study()
        self.arm = sample_arm()

    def verify_samples(self):
        boundaries = report.phase_boundaries(self.arm, self.study["protocol"])
        return report.sample_rows(self.arm, self.study["protocol"],
                                  self.study["environment"], boundaries)

    def test_order_requires_plan_prefix(self):
        self.study["arms"] = [self.arm]
        self.assertEqual(report.validate_arm_order(self.study), [(1, "adaptive")])
        self.study["arms"] = [self.arm, copy.deepcopy(self.arm)]
        with self.assertRaises(report.EvidenceError):
            report.validate_arm_order(self.study)

    def test_complete_requires_every_arm(self):
        self.study["complete"] = True
        self.study["arms"] = [self.arm]
        with self.assertRaises(report.EvidenceError):
            report.validate_arm_order(self.study)

    def test_sample_coverage(self):
        self.assertEqual([len(value) for value in self.verify_samples().values()],
                         [10, 10, 20])
        self.arm["samples"] = self.arm["samples"][8:]
        with self.assertRaises(report.EvidenceError):
            self.verify_samples()

    def test_refuses_boundary_crossing_and_bad_cpu_and_workload(self):
        for field, value in (("window_s", 2), ("cpu_percent_one_core", 99999),
                             ("workload_alive", True), ("elapsed_s", 100),
                             ("rss_mib", -1)):
            with self.subTest(field=field):
                self.arm = sample_arm()
                self.arm["samples"][0][field] = value
                with self.assertRaises(report.EvidenceError):
                    self.verify_samples()

    def test_refuses_inconsistent_phase_timing_and_overlap(self):
        self.arm["phase_boundaries_s"]["load"] = [14, 25]
        with self.assertRaises(report.EvidenceError):
            self.verify_samples()
        self.arm = sample_arm()
        self.arm["samples"][1]["elapsed_s"] = 6.5
        with self.assertRaises(report.EvidenceError):
            self.verify_samples()


def observed_arm(mode="adaptive"):
    fixture = sample_arm()
    fixture["mode"] = mode
    fixture["startup"] = {"schema_version": 1, "probe_mode": mode, "ebpf_compiled": True,
                          "stack_profiling_enabled": False,
                          "normal_interval_ms": 1000, "suspect_interval_ms": 1000,
                          "diagnostic_interval_ms": 1000,
                          "profiling_duration_sec": 15, "profiling_sample_hz": 49,
                          "cooldown_sec": 10}
    fixture.update(manager_ready=True, startup_records=1, log_parse_errors=0,
                   workload_exit_codes=[0],
                   tc_cleanup=[{"phase": "shutdown", "elapsed_s": 45.1,
                                "status": "clean", "remaining": 0}])
    fixture["observations"] = []
    fixture["rpc"] = []
    sequence = 0
    for phase, (start, end) in fixture["phase_boundaries_s"].items():
        for elapsed in range(start, end):
            sequence += 1
            state = "DIAGNOSTIC" if phase == "load" else "NORMAL"
            probes = sorted(report.expected_probes(mode, state))
            fixture["observations"].append({"phase": phase, "elapsed_s": elapsed+.5,
                                            "sample_sequence": sequence, "state": state,
                                            "requested": probes, "attached": probes.copy(),
                                            "failed": [], "probe_snapshot_ok": probes.copy(),
                                            "ready": True, "snapshot_ok": True,
                                            "probe_status": {
                                                p: {"requested": p in probes, "attached": p in probes,
                                                    "available": p in probes, "snapshot_ok": True,
                                                    "attach_error": 0, "snapshot_error": 0, "retry_count": 0}
                                                for p in report.ALL_PROBES}})
            fixture["rpc"].append({"phase": phase, "elapsed_s": elapsed+.7,
                                   "sample_sequence": sequence, "success": True,
                                   "grpc_code": 0, "retry_count": 0, "rpc_total_us": 150})
    if mode == "always-on":
        fixture["lifecycle"] = [
            {"probe": probe, "event": event, "error": 0, "mode": mode,
             "phase": phase, "elapsed_s": elapsed}
            for event, phase, elapsed in [("attached", "warmup", .01),
                                           ("detached", "shutdown", 45.1)]
            for probe in sorted(report.PROBES)]
    else:
        fixture["lifecycle"] = [
            {"probe": probe, "event": event, "error": 0, "mode": mode,
             "phase": phase, "elapsed_s": elapsed}
            for event, phase, elapsed in [("attached", "load", 15.01),
                                           ("detached", "recovery", 25.01)]
            for probe in sorted(report.PROBES)]
    return fixture


class ObservationTests(unittest.TestCase):
    def test_real_modes_and_startup_contract(self):
        for mode in report.MODES:
            arm = observed_arm(mode)
            self.assertEqual(report.validate_startup(arm), (1000, 1000, 1000))
            result = report.validate_observations(arm, arm["phase_boundaries_s"])
            self.assertEqual(len(result["load"]), 10)
            self.assertEqual(report.validate_rpc(arm, arm["phase_boundaries_s"]), 45)

    def test_no_ebpf_not_a_valid_live_measurement(self):
        arm = observed_arm("always-on")
        arm["startup"]["ebpf_compiled"] = False
        with self.assertRaises(report.EvidenceError):
            report.validate_startup(arm)

    def test_rejects_inconsistent_attach_and_snapshot_states(self):
        for key, value in (("attached", []), ("probe_snapshot_ok", []),
                           ("snapshot_ok", False), ("requested", []),
                           ("failed", ["TCP"]), ("attached", ["ONCPU"])):
            with self.subTest(key=key, value=value):
                arm = observed_arm("always-on")
                row = next(row for row in arm["observations"] if row["phase"] == "idle")
                row[key] = value
                with self.assertRaises(report.EvidenceError):
                    report.validate_observations(arm, arm["phase_boundaries_s"])

    def test_refuses_inactive_load_and_unrecovered_adaptive(self):
        arm = observed_arm()
        for row in arm["observations"]:
            if row["phase"] == "load":
                row.update(state="NORMAL", requested=[], attached=[], probe_snapshot_ok=[])
        with self.assertRaises(report.EvidenceError):
            report.validate_observations(arm, arm["phase_boundaries_s"])
        arm = observed_arm()
        for row in arm["observations"]:
            if row["phase"] == "recovery":
                probes = sorted(report.PROBES)
                row.update(state="COOLDOWN", requested=probes, attached=probes,
                           probe_snapshot_ok=probes)
        with self.assertRaises(report.EvidenceError):
            report.validate_observations(arm, arm["phase_boundaries_s"])

    def test_requires_acknowledged_rpc_in_each_phase(self):
        arm = observed_arm()
        for row in arm["rpc"]:
            if row["phase"] == "load":
                row["success"] = False
        with self.assertRaises(report.EvidenceError):
            report.validate_rpc(arm, arm["phase_boundaries_s"])


class LifecycleTests(unittest.TestCase):
    def test_reconciles_attach_and_detach_against_samples(self):
        for mode in report.MODES:
            arm = observed_arm(mode)
            stats = report.validate_lifecycle(arm, arm["phase_boundaries_s"])
            self.assertEqual(stats["TCP"]["attached"], 1)
            self.assertEqual(stats["TCP"]["detached"], 1)

    def test_missing_detach_cannot_claim_cleanup(self):
        arm = observed_arm("always-on")
        arm["lifecycle"].pop()
        with self.assertRaises(report.EvidenceError):
            report.validate_lifecycle(arm, arm["phase_boundaries_s"])

    def test_rejects_double_attach_and_snapshot_without_link(self):
        arm = observed_arm()
        arm["lifecycle"].insert(0, copy.deepcopy(arm["lifecycle"][0]))
        with self.assertRaises(report.EvidenceError):
            report.validate_lifecycle(arm, arm["phase_boundaries_s"])
        arm = observed_arm()
        arm["lifecycle"][0]["elapsed_s"] = 16
        arm["lifecycle"].sort(key=lambda row: row["elapsed_s"])
        with self.assertRaises(report.EvidenceError):
            report.validate_lifecycle(arm, arm["phase_boundaries_s"])

    def test_rejects_never_observed_rpc_success(self):
        arm = observed_arm()
        arm["rpc"][0]["sample_sequence"] = 99999
        with self.assertRaises(report.EvidenceError):
            report.validate_rpc(arm, arm["phase_boundaries_s"], arm["observations"])

    def test_transition_in_measurement_rejected(self):
        arm = observed_arm()
        arm["lifecycle"][0]["phase"] = "transition"
        with self.assertRaises(report.EvidenceError):
            report.validate_lifecycle(arm, arm["phase_boundaries_s"])


def paired_study():
    study = empty_study()
    study["environment"]["bpf_sha256"] = {name: "c"*64 for name in report.BPF_OBJECTS}
    for number, order in enumerate(study["protocol"]["order"], 1):
        for mode in order:
            arm = observed_arm(mode)
            fingerprints = {key: study["environment"][key]
                            for key in ("worker_sha256", "manager_sha256", "bpf_sha256")}
            arm.update(pair=number, worker_exit_code=0, manager_exit_code=0,
                       artifact_hashes_before=copy.deepcopy(fingerprints),
                       artifact_hashes_after=copy.deepcopy(fingerprints))
            study["arms"].append(arm)
    study["complete"] = True
    return study


class PairTests(unittest.TestCase):
    def test_weighted_cpu_and_nearest_rank(self):
        rows = [{"window_s": 1, "value": 10}, {"window_s": 2, "value": 40}]
        self.assertEqual(report.weighted_average(rows, "value"), 30)
        self.assertEqual(report.percentile95(list(range(1, 21))), 19)

    def test_valid_pairs_keep_independent_deltas_and_duty_cycle(self):
        data = paired_study()
        result = report.verify_and_summarize(data)
        self.assertEqual(result["accepted_pairs"], [1, 2])
        self.assertEqual(result["comparison_status"], "insufficient_complete_pairs")
        idle = result["paired_summary"]["idle"]
        self.assertEqual(idle["worker_cpu_mean_one_core_pct"]["median"], 0)
        self.assertEqual(idle["active_probe_fraction"]["paired_deltas"], [-1, -1])

    def test_low_exposure_and_bad_pair_do_not_enter_summary(self):
        data = paired_study()
        for row in data["arms"][0]["samples"]:
            if row["phase"] == "load":
                row["workload_cpu_percent_one_core"] = 0
                row["workload_windows"][0]["cpu_delta_ticks"] = 0
        result = report.verify_and_summarize(data)
        self.assertEqual(result["accepted_pairs"], [2])
        self.assertIn("load exposure", result["arms"][0]["reasons"][0])

    def test_load_mismatch_excludes_pair(self):
        data = paired_study()
        for row in data["arms"][0]["samples"]:
            if row["phase"] == "load":
                row["workload_cpu_percent_one_core"] = 55
                row["workload_windows"][0]["cpu_delta_ticks"] = 55
        result = report.verify_and_summarize(data)
        self.assertEqual(result["accepted_pairs"], [2])
        self.assertIn("imbalance", result["pairs"][0]["reasons"][0])

    def test_incomplete_and_runner_failures_not_promoted(self):
        data = paired_study()
        del data["arms"][2:]
        data["complete"] = False
        data["arms"][1].update(valid=False, invalid_reasons=["no BPF access"])
        result = report.verify_and_summarize(data)
        self.assertEqual(result["accepted_pairs"], [])
        self.assertEqual(result["paired_summary"], {})
        self.assertIn("no BPF access", result["pairs"][0]["reasons"][0])


class CliTests(unittest.TestCase):
    def test_raw_evidence_never_overwritten_and_incomplete_is_nonzero(self):
        with tempfile.TemporaryDirectory() as temp:
            raw = Path(temp) / "raw.json"
            original = json.dumps(empty_study())
            raw.write_text(original, encoding="utf-8")
            self.assertEqual(report.main([str(raw), "--output", str(raw)]), 1)
            self.assertEqual(raw.read_text(encoding="utf-8"), original)
            verified = Path(temp) / "verified.json"
            markdown = Path(temp) / "summary.md"
            self.assertEqual(report.main([str(raw), "--output", str(verified),
                                          "--markdown", str(markdown)]), 2)
            expected = json.loads(verified.read_text())
            self.assertEqual(expected["accepted_pairs"], [])
            self.assertIn("No independently valid", markdown.read_text())

    def test_cli_subprocess_malformed(self):
        with tempfile.TemporaryDirectory() as temp:
            raw = Path(temp) / "raw.json"
            raw.write_text("{malformed", encoding="utf-8")
            result = subprocess.run([sys.executable, report.__file__, str(raw)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn("probe evidence error", result.stderr)

    def test_markdown_does_not_claim_general_savings(self):
        text = report.markdown_summary(report.verify_and_summarize(paired_study()))
        self.assertIn("not establish a universal", text)
        self.assertIn("kernel BPF map/link memory", text)


class PreflightTests(unittest.TestCase):
    def test_preflight_preserves_real_blockers_and_missing_objects(self):
        data = empty_study()
        data["preflight_only"] = True
        data["preflight_blockers"] = ["missing_or_unreadable_kernel_device:cpu_stat_monitor",
                                      "missing_bpf_object:tcp_diag.bpf.o"]
        data["environment"]["worker_sha256"] = None
        data["environment"]["bpf_sha256"] = {"tcp_diag.bpf.o": None}
        result = report.verify_and_summarize(data)
        self.assertEqual(result["accepted_pairs"], [])
        self.assertEqual(result["preflight_blockers"], data["preflight_blockers"])
        self.assertIn("missing_bpf_object", report.markdown_summary(result))

    def test_blocked_evidence_cannot_promote_arms(self):
        data = paired_study()
        data["preflight_blockers"] = ["binary_or_bpf_artifacts_changed_during_arm"]
        with self.assertRaises(report.EvidenceError):
            report.verify_and_summarize(data)
        data["complete"] = False
        result = report.verify_and_summarize(data)
        self.assertEqual(result["accepted_pairs"], [])

    def test_malformed_sample_status_fails_closed(self):
        data = paired_study()
        data["arms"][0]["observations"][0]["state"] = []
        result = report.verify_and_summarize(data)
        self.assertFalse(result["arms"][0]["accepted"])


class RawMeasurementTests(unittest.TestCase):
    def test_raw_process_counters_must_reconcile(self):
        for field, value in (("cpu_delta_ticks", 2), ("rss_pages", 2048),
                             ("cpu_percent_one_core", 0), ("rss_mib", 3.0)):
            with self.subTest(field=field):
                data = paired_study()
                data["arms"][0]["samples"][0][field] = value
                result = report.verify_and_summarize(data)
                self.assertFalse(result["arms"][0]["accepted"])
                self.assertIn("disagrees", result["arms"][0]["reasons"][0])

    def test_raw_child_ticks_must_reconcile(self):
        data = paired_study()
        arm = data["arms"][0]
        row = next(row for row in arm["samples"] if row["phase"] == "load")
        row["workload_windows"][0]["cpu_delta_ticks"] = 1
        result = report.verify_and_summarize(data)
        self.assertFalse(result["arms"][0]["accepted"])
        self.assertIn("raw child ticks", result["arms"][0]["reasons"][0])


class ExperimentControlTests(unittest.TestCase):
    def test_reject_changed_seed_order_and_configured_controls(self):
        for field, value in (("seed", 12), ("cooldown_sec", 11), ("load_cpus", [0, 0]),
                             ("minimum_load_cpu_percent_per_worker", 0)):
            data = paired_study()
            data["protocol"][field] = value
            with self.subTest(field=field), self.assertRaises(report.EvidenceError):
                report.verify_and_summarize(data)

    def test_reject_changed_startup_timing(self):
        data = paired_study()
        data["arms"][0]["startup"]["cooldown_sec"] += 5
        result = report.verify_and_summarize(data)
        self.assertIn("timing differs", result["arms"][0]["reasons"][0])

    def test_reject_child_assignment_or_wrong_phase_rpc(self):
        data = paired_study()
        row = next(row for row in data["arms"][0]["samples"] if row["phase"] == "load")
        row["workload_windows"][0]["cpu"] = 99
        self.assertFalse(report.verify_and_summarize(data)["arms"][0]["accepted"])
        data = paired_study()
        row = next(row for row in data["arms"][0]["rpc"] if row["phase"] == "load")
        row.update(sample_sequence=99999)
        self.assertFalse(report.verify_and_summarize(data)["arms"][0]["accepted"])


class EvidenceIntegrityTests(unittest.TestCase):
    def test_detailed_probe_errors_cannot_claim_success(self):
        study = paired_study()
        arm = study["arms"][0]
        loaded = next(row for row in arm["observations"] if row["phase"] == "load")
        loaded["probe_status"]["TCP"]["attach_error"] = -5
        result = report.verify_and_summarize(study)
        self.assertFalse(result["arms"][0]["accepted"])
        self.assertIn("contradictory", result["arms"][0]["reasons"][0])

    def test_false_rpc_ack_cannot_count(self):
        study = paired_study()
        study["arms"][0]["rpc"][0]["grpc_code"] = 14
        result = report.verify_and_summarize(study)
        self.assertFalse(result["arms"][0]["accepted"])

    def test_changed_artifacts_and_missing_cleanup_fail_independently(self):
        for field, value in (("artifact_hashes_after", {}),
                             ("tc_cleanup", []),
                             ("tc_cleanup", [{"phase": "shutdown", "elapsed_s": 45.1,
                                              "status": "uncertain", "remaining": 1}])):
            with self.subTest(field=field):
                study = paired_study()
                study["arms"][0][field] = value
                result = report.verify_and_summarize(study)
                self.assertFalse(result["arms"][0]["accepted"])


class CoverageTests(unittest.TestCase):
    def test_sparse_worker_ack_coverage_rejected_even_with_cpu_windows(self):
        for keep_observations in (False, True):
            study = paired_study()
            arm = study["arms"][0]
            remaining = [row for row in arm["observations"] if row["phase"] != "idle"]
            idle = [row for row in arm["observations"] if row["phase"] == "idle"]
            discarded = {row["sample_sequence"] for row in idle[2:]}
            if not keep_observations:
                arm["observations"] = sorted(remaining + idle[:2], key=lambda row: row["elapsed_s"])
            arm["rpc"] = [row for row in arm["rpc"] if row["sample_sequence"] not in discarded]
            result = report.verify_and_summarize(study)
            self.assertFalse(result["arms"][0]["accepted"])
            self.assertIn("coverage", result["arms"][0]["reasons"][0])


class HostPairIntegrationTests(unittest.TestCase):
    def test_optional_host_context_does_not_invalidate_worker_pair(self):
        result = report.verify_and_summarize(paired_study())
        self.assertEqual(result["accepted_pairs"], [1, 2])
        self.assertEqual(result["paired_host_summary"], {})
        self.assertFalse(result["pairs"][0]["host_context"]["accepted"])

    def test_host_context_is_independent_matched_descriptive_pair(self):
        from test_report_host import fixture_window
        data = paired_study()
        data["environment"].update(host_cpu_context_scope="proc_stat_visible_cpu_set",
                                   host_cpu_online_count=2, cpu_quota_status="unlimited",
                                   cpu_quota_cores=None)
        for arm in data["arms"]:
            for row in arm["samples"]:
                row["host_cpu"] = fixture_window(row["elapsed_s"])
        result = report.verify_and_summarize(data)
        host = result["paired_host_summary"]
        self.assertEqual(host["accepted_pairs"], [1, 2])
        self.assertEqual(host["phases"]["idle"]["host_busy_mean_pct"]["median"], 0)
        self.assertIn("not isolate BPF overhead", report.markdown_summary(result))
        # A different visible CPU universe may not enter host comparison,
        # even when each separately has valid Worker measurements.
        for row in data["arms"][0]["samples"]:
            row["host_cpu"]["online_cpu_ids"] = [2, 3]
        result = report.verify_and_summarize(data)
        self.assertEqual(result["accepted_pairs"], [1, 2])
        self.assertEqual(result["paired_host_summary"]["accepted_pairs"], [2])


if __name__ == "__main__":
    unittest.main()
