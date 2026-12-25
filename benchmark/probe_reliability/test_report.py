import copy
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
        "protocol": {"pairs": 2, "seed": 12,
                     "phase_seconds": {"warmup": 5, "idle": 10,
                                       "load": 10, "recovery": 20},
                     "sample_interval_s": 1, "cpu_workers": 1,
                     "order": [["adaptive", "always-on"],
                               ["always-on", "adaptive"]]},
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
                         "window_s": 1, "cpu_percent_one_core": 1.2,
                         "rss_mib": 4.0, "workload_alive": phase == "load"}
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


if __name__ == "__main__":
    unittest.main()
