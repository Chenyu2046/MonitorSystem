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


if __name__ == "__main__":
    unittest.main()
