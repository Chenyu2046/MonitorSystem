#!/usr/bin/env python3
"""Export thesis-ready CSV tables from independently verified raw probe evidence."""
import argparse
import csv
import json
import sys
from pathlib import Path

from report import EvidenceError, MEASURED_PHASES, PAIR_METRICS, load_evidence, verify_and_summarize
from report_host import HOST_METRICS


def safe_cell(value):
    # Status/reason strings can originate from logs. Spreadsheet formulas must
    # stay literal; numeric negative deltas remain actual numbers.
    if isinstance(value, str) and value.startswith(("=", "+", "-", "@", "\t", "\r")):
        return "'" + value
    return value


def write_csv(path, columns, rows):
    with path.open("x", encoding="utf-8-sig", newline="") as file:
        # Stable output bytes for Git, manifest hashing and Unix/Windows readers.
        # UTF-8 BOM preserves spreadsheet character detection; LF avoids
        # platform-specific CRLF normalization changing a verified artifact.
        writer = csv.writer(file, lineterminator="\n")
        writer.writerow(columns)
        for row in rows:
            writer.writerow([safe_cell(row.get(column, "")) for column in columns])


WORKER_FIELDS = ("samples", "covered_seconds", "phase_seconds", "worker_cpu_mean_one_core_pct",
                 "worker_cpu_p95_one_core_pct", "rss_mean_mib", "rss_p95_mib",
                 "active_probe_fraction", "workload_cpu_mean_one_core_pct")


def table_rows(report):
    # Publish all attempted/planned arm statuses, including invalid or
    # unexecuted arms, while numeric tables include matched accepted arms only.
    evaluated = {(item["pair"], item["mode"]): item for item in report["arms"]}
    accepted_pairs = set(report["accepted_pairs"])
    accepted_host_pairs = set(report["paired_host_summary"].get("accepted_pairs", []))
    statuses, worker, deltas, summaries, host = [], [], [], [], []
    for pair, order in enumerate(report["protocol"]["order"], 1):
        for position, mode in enumerate(order, 1):
            item = evaluated.get((pair, mode))
            status = {"pair": pair, "order_within_pair": position, "mode": mode,
                      "executed": item is not None,
                      "runner_valid": "" if item is None else item["runner_valid"],
                      "verifier_accepted": False if item is None else item["accepted"],
                      "pair_accepted": pair in accepted_pairs,
                      "reasons_json": json.dumps(["arm not executed"] if item is None else item["reasons"],
                                                 ensure_ascii=False)}
            statuses.append(status)
            if item is None or not item["accepted"] or pair not in accepted_pairs:
                continue
            for phase in MEASURED_PHASES:
                row = {"pair": pair, "mode": mode, "phase": phase}
                row.update({field: item["metrics"][phase][field] for field in WORKER_FIELDS})
                worker.append(row)
                if pair in accepted_host_pairs:
                    context = item["host_context"]["metrics"][phase]
                    host.append({"pair": pair, "mode": mode, "phase": phase,
                                 "sample_count": context["sample_count"],
                                 "covered_seconds": context["covered_seconds"],
                                 **{metric: context[metric] for metric in HOST_METRICS}})
    for pair in report["pairs"]:
        if pair["accepted"]:
            for phase, values in pair["adaptive_minus_always_on"].items():
                deltas.append({"pair": pair["pair"], "phase": phase, **values})
    for phase, values in report["paired_summary"].items():
        for metric, summary in values.items():
            summaries.append({"phase": phase, "metric": metric,
                              "pairs": len(summary["paired_deltas"]),
                              "median_adaptive_minus_always_on": summary["median"],
                              "minimum": summary["min"], "maximum": summary["max"],
                              "negative_pairs": summary["negative_pairs"]})
    return statuses, worker, deltas, summaries, host


def export_tables(report, directory):
    """Write into a newly created private directory; don't replace prior results."""
    directory = Path(directory)
    directory.mkdir(mode=0o700, parents=False, exist_ok=False)
    statuses, worker, deltas, summaries, host = table_rows(report)
    write_csv(directory/"arm-status.csv",
              ("pair", "order_within_pair", "mode", "executed", "runner_valid",
               "verifier_accepted", "pair_accepted", "reasons_json"), statuses)
    write_csv(directory/"worker-phase-metrics.csv", ("pair", "mode", "phase")+WORKER_FIELDS, worker)
    write_csv(directory/"paired-deltas.csv", ("pair", "phase")+PAIR_METRICS, deltas)
    write_csv(directory/"paired-summary.csv",
              ("phase", "metric", "pairs", "median_adaptive_minus_always_on",
               "minimum", "maximum", "negative_pairs"), summaries)
    write_csv(directory/"host-context.csv",
              ("pair", "mode", "phase", "sample_count", "covered_seconds")+HOST_METRICS, host)
    result = {"schema_version": 1, "comparison_status": report["comparison_status"],
              "study_complete": report["study_complete"], "accepted_pairs": report["accepted_pairs"],
              "preflight_blockers": report["preflight_blockers"],
              "host_context_pairs": report["paired_host_summary"].get("accepted_pairs", []),
              "numeric_tables": "Only accepted matched arms; no fabricated measurements for excluded arms",
              "units": {"worker_cpu": "percent of one logical CPU", "rss": "MiB",
                        "host": "procfs-visible CPU context; not isolated BPF overhead",
                        "delta": "adaptive minus always-on"}}
    with (directory/"study-status.json").open("x", encoding="utf-8") as output:
        json.dump(result, output, indent=2, ensure_ascii=False, allow_nan=False)
        output.write("\n")
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("evidence", type=Path, help="raw runner JSON")
    parser.add_argument("--out", type=Path, required=True, help="new output directory")
    args = parser.parse_args(argv)
    try:
        result = verify_and_summarize(load_evidence(args.evidence))
        export_tables(result, args.out)
    except (EvidenceError, OSError) as error:
        print(f"CSV export error: {error}", file=sys.stderr)
        return 1
    return 0 if result["comparison_status"] == "valid_paired_description" else 2


if __name__ == "__main__":
    raise SystemExit(main())
