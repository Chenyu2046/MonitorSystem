"""Integrity tests with synthetic blocked fixtures, not actual probe results."""
import json
from pathlib import Path
import tempfile
import unittest

import evidence_bundle as bundle
import report
from test_report import empty_study, paired_study


class BundleTests(unittest.TestCase):
    def create(self, directory, study=None):
        directory = Path(directory)
        raw = directory/"raw.json"
        raw.write_text(json.dumps(empty_study() if study is None else study), encoding="utf-8")
        out = directory/"bundle"
        manifest = bundle.create_bundle(raw, out)
        return raw, out, manifest

    def test_bundle_reproduces_exact_bytes_and_blocks_missing_experiment(self):
        with tempfile.TemporaryDirectory() as temp:
            raw, out, manifest = self.create(temp)
            self.assertEqual((out/"result.json").read_bytes(), raw.read_bytes())
            self.assertEqual(bundle.check_bundle(out), manifest)
            self.assertEqual(bundle.main(["check", str(out)]), 2)
            with self.assertRaises(FileExistsError):
                bundle.create_bundle(raw, out)

    def test_numeric_tables_and_summary_reproduce_from_fixture_pairs(self):
        with tempfile.TemporaryDirectory() as temp:
            _, out, manifest = self.create(temp, paired_study())
            self.assertEqual(manifest["accepted_pairs"], [1, 2])
            self.assertEqual(bundle.check_bundle(out), manifest)

    def test_changed_raw_or_derived_file_rejected(self):
        for filename in ("result.json", "verified.json", "summary.md", "tables/paired-deltas.csv"):
            with self.subTest(filename=filename), tempfile.TemporaryDirectory() as temp:
                _, out, _ = self.create(temp)
                target = out/filename
                target.write_bytes(target.read_bytes()+b"\n")
                with self.assertRaises(report.EvidenceError):
                    bundle.check_bundle(out)

    def test_rewritten_manifest_hash_is_not_enough_if_derivation_differs(self):
        with tempfile.TemporaryDirectory() as temp:
            _, out, manifest = self.create(temp)
            target = out/"summary.md"
            target.write_text("fake saving claim", encoding="utf-8")
            manifest["files"]["summary.md"] = bundle.file_identity(target)
            (out/"manifest.json").write_text(bundle.encode_json(manifest), encoding="utf-8")
            with self.assertRaisesRegex(report.EvidenceError, "does not reproduce"):
                bundle.check_bundle(out)

    def test_symlink_and_unexpected_manifest_paths_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            raw, out, _ = self.create(temp)
            target = out/"result.json"
            target.unlink()
            target.symlink_to(raw)
            with self.assertRaisesRegex(report.EvidenceError, "not regular"):
                bundle.check_bundle(out)
        with tempfile.TemporaryDirectory() as temp:
            _, out, manifest = self.create(temp)
            manifest["files"]["../private-file"] = {"bytes": 0, "sha256": "0"*64}
            (out/"manifest.json").write_text(bundle.encode_json(manifest), encoding="utf-8")
            with self.assertRaisesRegex(report.EvidenceError, "unsafe"):
                bundle.check_bundle(out)


if __name__ == "__main__":
    unittest.main()
