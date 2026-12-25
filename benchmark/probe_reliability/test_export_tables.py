"""CSV export assertions; the fixtures are never experimental evidence."""
import csv
import json
from pathlib import Path
import tempfile
import unittest

import export_tables
import report
from test_report import empty_study, paired_study


def rows(path):
    with path.open(encoding="utf-8-sig", newline="") as file:
        return list(csv.DictReader(file))


class CsvExportTests(unittest.TestCase):
    def test_export_exact_matched_rows_and_explicit_units(self):
        study = paired_study()
        result = report.verify_and_summarize(study)
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp)/"tables"
            returned = export_tables.export_tables(result, out)
            self.assertEqual(returned["accepted_pairs"], [1, 2])
            self.assertEqual(len(rows(out/"arm-status.csv")), 4)
            self.assertEqual(len(rows(out/"worker-phase-metrics.csv")), 12)
            self.assertEqual(len(rows(out/"paired-deltas.csv")), 6)
            self.assertEqual(len(rows(out/"paired-summary.csv")), 3*len(report.PAIR_METRICS))
            self.assertEqual(rows(out/"host-context.csv"), [])
            self.assertEqual(returned["units"]["rss"], "MiB")
            table_bytes = (out/"worker-phase-metrics.csv").read_bytes()
            self.assertTrue(table_bytes.startswith(b"\xef\xbb\xbf"))
            self.assertNotIn(b"\r\n", table_bytes)
            with self.assertRaises(FileExistsError):
                export_tables.export_tables(result, out)

    def test_blocked_preflight_exports_status_without_fake_numeric_values(self):
        study = empty_study()
        study["preflight_only"] = True
        study["preflight_blockers"] = ["missing_or_unreadable_kernel_device:cpu_stat_monitor"]
        result = report.verify_and_summarize(study)
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp)/"tables"
            status = export_tables.export_tables(result, out)
            self.assertEqual(status["accepted_pairs"], [])
            self.assertEqual(len(rows(out/"arm-status.csv")), 4)
            self.assertTrue(all(row["executed"] == "False" for row in rows(out/"arm-status.csv")))
            for name in ("worker-phase-metrics.csv", "paired-deltas.csv", "paired-summary.csv", "host-context.csv"):
                self.assertEqual(rows(out/name), [])
            self.assertIn("missing_or_unreadable", json.dumps(status))

    def test_excluded_matched_pair_does_not_leak_one_arm_values(self):
        study = paired_study()
        study["arms"][0].update(valid=False, invalid_reasons=["intentional_fixture"])
        result = report.verify_and_summarize(study)
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp)/"tables"
            export_tables.export_tables(result, out)
            self.assertEqual({row["pair"] for row in rows(out/"worker-phase-metrics.csv")}, {"2"})

    def test_spreadsheet_formula_text_is_literal_but_negative_number_stays_numeric(self):
        self.assertEqual(export_tables.safe_cell("=A1+A2"), "'=A1+A2")
        self.assertEqual(export_tables.safe_cell("@test"), "'@test")
        self.assertEqual(export_tables.safe_cell(-2.5), -2.5)


if __name__ == "__main__":
    unittest.main()
