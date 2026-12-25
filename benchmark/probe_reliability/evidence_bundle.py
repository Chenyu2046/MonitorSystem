#!/usr/bin/env python3
"""Create and recheck a portable unsigned evidence bundle for reproducibility.

An SHA-256 manifest detects accidental changes and the verifier recomputes the
derived outputs. The manifest is not a digital signature or proof of the origin
of experimental measurements.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import sys
import tempfile

import export_tables
import report
import report_host


TABLES = ("arm-status.csv", "worker-phase-metrics.csv", "paired-deltas.csv",
          "paired-summary.csv", "host-context.csv", "study-status.json")
EXPECTED = {"result.json", "verified.json", "summary.md"} | {"tables/"+name for name in TABLES}
MAX_FILE_BYTES = 64 * 1024 * 1024
CODE_FILES = (Path(report.__file__), Path(report_host.__file__), Path(export_tables.__file__))


def require(condition, message):
    if not condition:
        raise report.EvidenceError(message)


def file_identity(path):
    info = path.lstat()
    require(stat.S_ISREG(info.st_mode), f"not regular file: {path.name}")
    require(info.st_size <= MAX_FILE_BYTES, f"file exceeds evidence limit: {path.name}")
    sha = hashlib.sha256()
    length = 0
    with path.open("rb") as source:
        for block in iter(lambda: source.read(128*1024), b""):
            length += len(block)
            require(length <= MAX_FILE_BYTES, f"file exceeds evidence limit: {path.name}")
            sha.update(block)
    require(length == info.st_size, f"file was changed while reading: {path.name}")
    return {"bytes": length, "sha256": sha.hexdigest()}


def code_identity():
    return {path.name: file_identity(path.resolve())["sha256"] for path in CODE_FILES}


def encode_json(value):
    return json.dumps(value, indent=2, ensure_ascii=False, allow_nan=False)+"\n"


def write_private(path, content):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8", newline="") as file:
        file.write(content)
        file.flush()
        os.fsync(file.fileno())


def create_bundle(raw, out):
    raw = Path(raw).resolve()
    out = Path(out)
    file_identity(raw)
    out.mkdir(mode=0o700, parents=False, exist_ok=False)
    # Freeze the exact received artifact first, then verify that copy. The
    # derived tables and report can never describe different source bytes.
    target = out/"result.json"
    with raw.open("rb") as source, target.open("xb") as copied:
        shutil.copyfileobj(source, copied, length=128*1024)
    os.chmod(target, 0o600)
    file_identity(target)
    result = report.verify_and_summarize(report.load_evidence(target))
    write_private(out/"verified.json", encode_json(result))
    write_private(out/"summary.md", report.markdown_summary(result))
    export_tables.export_tables(result, out/"tables")
    manifest = {
        "schema_version": 1, "kind": "kernscope_unsigned_reproducible_evidence",
        "source_revision_declared": result["environment"].get("source_revision_declared"),
        "comparison_status": result["comparison_status"],
        "accepted_pairs": result["accepted_pairs"],
        "verifier_source_sha256": code_identity(),
        "files": {name: file_identity(out/name) for name in sorted(EXPECTED)},
        "integrity_notice": "Unsigned manifest; hashes and recomputation detect changes, "
                            "not authorship or claim of causal/production performance.",
    }
    write_private(out/"manifest.json", encode_json(manifest))
    return manifest


def check_bundle(directory):
    directory = Path(directory)
    require(directory.is_dir() and not directory.is_symlink(),
            "bundle directory must be a real directory")
    top = {entry.name for entry in directory.iterdir()}
    require(top == {"result.json", "verified.json", "summary.md", "tables", "manifest.json"},
            "unexpected or missing bundle top-level entry")
    require((directory/"tables").is_dir() and not (directory/"tables").is_symlink(),
            "tables is not a regular directory")
    require({entry.name for entry in (directory/"tables").iterdir()} == set(TABLES),
            "unexpected or missing exported table")
    manifest_path = directory/"manifest.json"
    file_identity(manifest_path)
    manifest = report.load_evidence(manifest_path)
    require(isinstance(manifest, dict) and type(manifest.get("schema_version")) is int
            and manifest["schema_version"] == 1
            and manifest.get("kind") == "kernscope_unsigned_reproducible_evidence",
            "unrecognized evidence manifest")
    files = manifest.get("files")
    require(isinstance(files, dict) and set(files) == EXPECTED,
            "invalid/unsafe bundle file inventory")
    for name in sorted(EXPECTED):
        require(files[name] == file_identity(directory/name), f"hash or byte count changed: {name}")
    require(manifest.get("verifier_source_sha256") == code_identity(),
            "verifier implementation changed; recheck with the recorded code revision")
    result = report.verify_and_summarize(report.load_evidence(directory/"result.json"))
    require(manifest.get("comparison_status") == result["comparison_status"] and
            manifest.get("accepted_pairs") == result["accepted_pairs"] and
            manifest.get("source_revision_declared") == result["environment"].get("source_revision_declared"),
            "manifest result metadata disagrees with independently verified raw evidence")
    require((directory/"verified.json").read_text(encoding="utf-8") == encode_json(result),
            "derived JSON does not reproduce from raw evidence")
    require((directory/"summary.md").read_text(encoding="utf-8") == report.markdown_summary(result),
            "derived Markdown does not reproduce from raw evidence")
    with tempfile.TemporaryDirectory() as temp:
        regenerated = Path(temp)/"tables"
        export_tables.export_tables(result, regenerated)
        for name in TABLES:
            require((regenerated/name).read_bytes() == (directory/"tables"/name).read_bytes(),
                    f"derived table does not reproduce: {name}")
    return manifest


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="method", required=True)
    create = modes.add_parser("create")
    create.add_argument("evidence", type=Path)
    create.add_argument("--out", type=Path, required=True)
    check = modes.add_parser("check")
    check.add_argument("bundle", type=Path)
    args = parser.parse_args(argv)
    try:
        if args.method == "create":
            manifest = create_bundle(args.evidence, args.out)
        else:
            manifest = check_bundle(args.bundle)
    except (report.EvidenceError, OSError, UnicodeError) as error:
        print(f"bundle verification failed: {error}", file=sys.stderr)
        return 1
    print(f"{args.method}: integrity OK; experiment status={manifest['comparison_status']}; "
          f"accepted pairs={len(manifest['accepted_pairs'])}")
    return 0 if manifest["comparison_status"] == "valid_paired_description" else 2


if __name__ == "__main__":
    raise SystemExit(main())
