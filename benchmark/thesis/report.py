#!/usr/bin/env python3
"""Archive one trial's real Manager samples, rule results and Worker state timeline."""
import argparse
import csv
from datetime import datetime, timezone
import json
import math
from pathlib import Path
import re
import statistics
import sys
import urllib.parse
import urllib.request

STATE = r"\bstate=(NORMAL|SUSPECT|DIAGNOSTIC|PROFILING|COOLDOWN)\b"
BROWSER_LOCAL = urllib.request.build_opener(
    urllib.request.ProxyHandler({}))


def utc(s):
    value = datetime.fromisoformat(s)
    if value.tzinfo is None:
        raise ValueError("phase timestamps must include timezone")
    return value.timestamp()


def sample_time(row):
    t = row["timestamp"]
    return int(t["seconds"]) + int(t.get("nanos", 0)) * 1e-9


def read_evidence(port, path, params):
    url = f"http://127.0.0.1:{port}{path}?{urllib.parse.urlencode(params)}"
    with BROWSER_LOCAL.open(url, timeout=10) as result:
        return json.load(result)


def time_bounds(meta):
    phases = {}
    for event in meta["phase_events"]:
        bounds = phases.setdefault(event["phase"], {})
        name = event["event"]
        if name in bounds:
            raise ValueError(f"duplicate phase event: {event['phase']}:{name}")
        bounds[name] = utc(event["utc"])
    main = phases["control"] if meta["scenario"] == "normal" else phases["fault"]
    start, end = phases["baseline"]["start"], phases["recovery"]["end"]
    positive_start = main["start"] if meta["scenario"] == "normal" else main["launch"]
    positive_end = main["end"] if meta["scenario"] == "normal" else main["process_exit_observed"]
    if not start <= positive_start < positive_end <= end:
        raise ValueError("invalid or reversed run boundaries")
    return start, positive_start, positive_end, end


def classify(rows, bounds, scenario, cut):
    start, on, off, stop = bounds
    # QueryPerformance uses DB timestamps with seconds resolution. Exclude points
    # near boundaries where the ordering relative to the load is ambiguous.
    step = cut["guard_sec"]
    result = []
    for r in sorted(rows, key=sample_time):
        t = sample_time(r)
        if not start <= t <= stop:
            continue
        phase = "fault" if on < t < off else ("baseline" if t <= on else "recovery")
        excluded = any(abs(t - edge) <= step for edge in (on, off))
        positive = phase == "fault" and scenario != "normal"
        n = {k: float(r[k]) for k in
             ("cpu_percent", "mem_used_percent", "disk_util_percent", "send_rate", "rcv_rate",
              "health_score", "anomaly_score") if k in r and r[k] is not None}
        static = (any(n[k] >= cut[k] for k in ("cpu_percent", "mem_used_percent",
                                              "disk_util_percent") if k in n) or
                  any(n[k] >= cut["net_kib_s"] for k in ("send_rate", "rcv_rate") if k in n))
        ready = bool(r.get("health_valid")) and "anomaly_score" in n
        result.append(dict(utc=datetime.fromtimestamp(t, timezone.utc).isoformat(), epoch=t,
                           phase=phase if scenario != "normal" or phase != "fault" else "control",
                           truth=int(positive), excluded=int(excluded), health_ready=int(ready),
                           static_alert=int(static), statistical_alert=int(n["anomaly_score"] >= cut["anomaly"]) if ready else None,
                           health_state=r.get("state"), **n))
    return result


def counts(rows, key, start):
    ans = dict(tp=0, tn=0, fp=0, fn=0, trigger_samples=0, first_fault_alert_sec=None)
    for r in rows:
        p, truth = r[key], r["truth"]
        ans[("t" if p == truth else "f") + ("p" if p else "n")] += 1
        ans["trigger_samples"] += p
        if p and truth and ans["first_fault_alert_sec"] is None:
            ans["first_fault_alert_sec"] = round(r["epoch"] - start, 3)
    negatives = ans["tn"] + ans["fp"]
    ans["fpr"] = ans["fp"] / negatives if negatives else None
    return ans


def states(log, start, stop, off):
    events = []
    for line in log.splitlines():
        if not line.startswith("[KernScope] "):
            continue
        time = re.search(r"\btimestamp_ms=(\d+)\b", line)
        state = re.search(STATE, line)
        if time and state and start <= int(time[1]) / 1000 <= stop:
            if not events or events[-1]["state"] != state[1]:
                events.append(dict(epoch=int(time[1]) / 1000, state=state[1]))
    normal = next((x["epoch"] for i, x in enumerate(events)
                   if i > 0 and x["state"] == "NORMAL" and x["epoch"] >= off), None)
    return events, round(normal - off, 3) if normal is not None else None


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--run", type=Path, required=True)
    p.add_argument("--worker-log", type=Path, required=True)
    p.add_argument("--host", required=True, help="exact Manager server_name")
    p.add_argument("--port", type=int, default=3000, help="loopback Dashboard port")
    p.add_argument("--cpu", type=float, required=True)
    p.add_argument("--memory", type=float, required=True)
    p.add_argument("--disk", type=float, required=True)
    p.add_argument("--net-kib-s", type=float, required=True)
    p.add_argument("--anomaly", type=float, required=True, help="Manager anomaly score 0..1")
    p.add_argument("--guard-sec", type=float, default=1.0)
    p.add_argument("--expected-root", action="append", default=[],
                   help="expected exact rule root-cause enum; may repeat; required for fault")
    a = p.parse_args()
    cut = dict(cpu_percent=a.cpu, mem_used_percent=a.memory, disk_util_percent=a.disk,
               net_kib_s=a.net_kib_s, anomaly=a.anomaly, guard_sec=a.guard_sec)
    if (not all(math.isfinite(v) for v in cut.values()) or
        any(not 0 <= v <= 100 for v in (a.cpu, a.memory, a.disk)) or
        not 0 <= a.anomaly <= 1 or a.net_kib_s <= 0 or a.guard_sec < 1):
        p.error("invalid thresholds: positive network rate, 0–100 percent, 0–1 anomaly, guard >= 1 sec")
    meta = json.loads((a.run / "metadata.json").read_text())
    if not meta.get("complete"):
        p.error("incomplete workload metadata; no result will be scored")
    if meta["scenario"] != "normal" and not a.expected_root:
        p.error("--expected-root must be set before scoring a fault")
    bounds = time_bounds(meta)
    start, on, off, stop = bounds
    now = datetime.now(timezone.utc).timestamp()
    age_hours = max(1, math.ceil((now - start + 60) / 3600))
    if not 1 <= age_hours <= 168 or stop > now + 2:
        p.error("invalid/old trial time; check host clock and archive shortly after completion")
    host = urllib.parse.quote(a.host, safe="")
    out = a.run / "diagnosis"
    out.mkdir(mode=0o700)
    def archive(name, value):
        (out / name).write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n",
                                encoding="utf-8")
    raw = read_evidence(a.port, f"/api/performance/{host}", {"hours": age_hours, "profile": "HEALTH_SCORE"})
    archive("manager-performance.json", raw)
    rows = raw.get("records", [])
    if not rows or any(r.get("server_name") != a.host for r in rows):
        p.error("no real records or unexpected host; raw data preserved")
    if int(raw.get("total_count", len(rows))) > len(rows) and min(map(sample_time, rows)) > start:
        p.error("Manager results truncated inside test window; use a shorter/cleaner dataset")
    payloads, incidents = [], []
    for page in range(1, 101):
        payload = read_evidence(a.port, "/api/incidents",
                                {"server_name": a.host, "hours": age_hours, "page": page, "page_size": 50})
        payloads.append(payload)
        batch = payload.get("incidents", [])
        if any(r.get("server_name") != a.host for r in batch):
            p.error("unexpected host in incident results")
        incidents.extend(batch)
        if len(incidents) >= int(payload.get("total_count", len(incidents))):
            break
        if not batch:
            p.error("incident pagination incomplete")
    else:
        p.error("incident pagination too large")
    archive("manager-incidents.json", payloads)
    result = classify(rows, bounds, meta["scenario"], cut)
    paired = [r for r in result if not r["excluded"] and r["health_ready"]]
    if not result:
        p.error("no real performance samples during test window")
    keys = list(dict.fromkeys(k for r in result for k in r))
    with (out / "score-timeline.csv").open("x", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, keys)
        writer.writeheader()
        writer.writerows(result)
    log = a.worker_log.read_text(errors="replace")
    (out / "worker.log").write_text(log, encoding="utf-8")
    transitions, recovery = states(log, start, stop, off)
    found = [i for i in incidents if on <= int(i.get("start_time_ms", 0)) / 1000 <= off]
    roots = sorted({x["type"] for i in found for x in i.get("root_causes", []) if x.get("type")})
    labels = {r["truth"] for r in paired}
    summary = dict(
        status="ok" if labels == ({0} if meta["scenario"] == "normal" else {0, 1}) and transitions
        else "incomplete_observation",
        thresholds=cut, covered_samples=len(result), paired_samples=len(paired),
        sample_counts_are_not_incident_counts=True,
        statistical_health_not_ready=sum(not r["health_ready"] for r in result),
        static=counts(paired, "static_alert", on),
        statistical=counts(paired, "statistical_alert", on), states=transitions,
        back_to_normal_sec=recovery, incident_ids=[i["id"] for i in found], root_causes=roots,
        root_cause_hit=bool(set(roots) & set(a.expected_root)) if a.expected_root else None,
        phase_health={phase: dict(samples=len(values), mean=statistics.mean(values),
                                  minimum=min(values)) for phase in ("baseline", "control", "fault", "recovery")
                      if (values := [r["health_score"] for r in paired
                                     if r["phase"] == phase and "health_score" in r])},
    )
    archive("summary.json", summary)
    print(f'{out}: {summary["status"]}, {len(paired)} paired samples')
    return 0 if summary["status"] == "ok" else 2


if __name__ == "__main__":
    sys.exit(main())
