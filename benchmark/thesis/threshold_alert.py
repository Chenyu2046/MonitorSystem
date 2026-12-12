#!/usr/bin/env python3
"""Convert a real threshold crossing in a recorded incident to AI A/B input."""
import argparse
import csv
from datetime import datetime, timezone
import json
import math
from pathlib import Path


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--run", type=Path, required=True)
    p.add_argument("--incident-id", required=True)
    p.add_argument("--metric", required=True,
                   choices=["cpu_percent", "mem_used_percent", "disk_util_percent", "net_rx_kib_s", "net_tx_kib_s"])
    p.add_argument("--out", type=Path, required=True)
    a = p.parse_args()
    d = a.run / "diagnosis"
    summary = json.loads((d / "summary.json").read_text())
    incidents = [i for payload in json.loads((d / "manager-incidents.json").read_text())
                 for i in payload["incidents"] if str(i["id"]) == a.incident_id]
    if len(incidents) != 1 or a.incident_id not in map(str, summary["incident_ids"]):
        p.error("incident is missing, duplicated, or not associated with the fault window")
    i = incidents[0]
    if i.get("active") or int(i.get("end_time_ms", 0)) <= int(i["start_time_ms"]):
        p.error("choose a closed incident with an observed end timestamp")
    signal = {"net_rx_kib_s": "rcv_rate", "net_tx_kib_s": "send_rate"}.get(a.metric, a.metric)
    cut = float(summary["thresholds"]["net_kib_s" if a.metric.startswith("net_") else signal])
    with (d / "score-timeline.csv").open(newline="") as f:
        for row in csv.DictReader(f):
            t = float(row["epoch"])
            if (row["phase"] != "fault" or row["excluded"] != "0" or
                not int(i["start_time_ms"]) <= t * 1000 <= int(i["end_time_ms"]) or
                not row.get(signal)):
                continue
            observed = float(row[signal])
            if math.isfinite(observed) and observed >= cut:
                alert = dict(server_name=i["server_name"], incident_id=a.incident_id,
                             metric=a.metric, threshold=cut, observed=observed, operator="gte",
                             timestamp_utc=datetime.fromtimestamp(t, timezone.utc).isoformat().replace("+00:00", "Z"))
                with a.out.open("x", encoding="utf-8") as out:
                    out.write(json.dumps(alert, ensure_ascii=False, indent=2) + "\n")
                print(a.out)
                return
    p.error("no actual crossing for this metric within the closed incident; no alert synthesized")


if __name__ == "__main__":
    main()
