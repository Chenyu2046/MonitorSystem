"""Independent validation of optional /proc/stat host CPU context.

Host counters reflect all CPU activity visible to procfs, potentially outside
the Worker and experiment. Their values are context, not attributable eBPF
CPU cost. An unavailable host window never becomes a numeric zero.
"""
import math
import statistics

BASE_TICKS = ("user", "nice", "system", "idle", "iowait", "irq", "softirq", "steal")
FIELDS = BASE_TICKS + ("guest", "guest_nice")
BUSY_FIELDS = ("user", "nice", "system", "irq", "softirq")
PHASES = ("idle", "load", "recovery")


class HostContextError(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise HostContextError(message)


def finite(value, name, *, minimum=0.0):
    require(type(value) in (int, float) and math.isfinite(value) and value >= minimum,
            f"invalid {name}")
    return float(value)


def nonnegative_integer(value, name):
    require(type(value) is int and value >= 0, f"invalid {name}")
    return value


def environment_context(environment):
    require(environment.get("host_cpu_context_scope") == "proc_stat_visible_cpu_set",
            "host_context_not_recorded")
    online = nonnegative_integer(environment.get("host_cpu_online_count"), "host online count")
    require(online > 0, "host online count is zero")
    clock = nonnegative_integer(environment.get("clock_ticks"), "clock tick frequency")
    require(clock > 0, "clock tick frequency is zero")
    quota_status = environment.get("cpu_quota_status")
    require(quota_status in ("limited", "unlimited", "unavailable"), "invalid CPU quota status")
    quota = environment.get("cpu_quota_cores")
    if quota_status == "limited":
        finite(quota, "cgroup quota cores", minimum=1e-9)
    else:
        require(quota is None, "unavailable/unlimited CPU quota must have no numeric limit")
    return online, clock


def verify_window(record, *, start, end, previous_end, cadence, online_count, clock_ticks):
    require(isinstance(record, dict), "host CPU window missing")
    require(record.get("source") == "proc_stat", "unknown CPU source")
    require(record.get("status") == "ok", "host CPU window unavailable")
    ids = record.get("online_cpu_ids")
    require(isinstance(ids, list) and len(ids) == online_count and
            all(type(value) is int and value >= 0 for value in ids) and
            ids == sorted(set(ids)), "invalid or changed visible online CPU IDs")
    require(record.get("online_cpu_count") == online_count and type(record["online_cpu_count"]) is int,
            "host online CPU count disagrees with IDs")
    elapsed = finite(record.get("elapsed_s"), "elapsed host time")
    window = finite(record.get("window_s"), "host window duration", minimum=.001)
    require(.5*cadence <= window <= 2*cadence, "irregular host window")
    require(start-.002 <= elapsed-window <= elapsed <= end+.002,
            "host window crosses phase boundary")
    require(elapsed-window >= previous_end-.002, "overlapping host CPU windows")
    ticks = record.get("delta_ticks")
    require(isinstance(ticks, dict) and set(ticks) == set(FIELDS), "host tick fields incomplete")
    for key, value in ticks.items():
        nonnegative_integer(value, f"tick {key}")
    require(ticks["guest"] <= ticks["user"] and ticks["guest_nice"] <= ticks["nice"],
            "guest ticks exceed their inclusive user/nice counters")
    total = sum(ticks[field] for field in BASE_TICKS)
    busy = sum(ticks[field] for field in BUSY_FIELDS)
    require(total > 0 and type(record.get("total_ticks")) is int and record["total_ticks"] == total,
            "host total tick mismatch or zero interval")
    expected = {
        "busy_percent": 100*busy/total,
        "idle_percent": 100*ticks["idle"]/total,
        "iowait_percent": 100*ticks["iowait"]/total,
        "steal_percent": 100*ticks["steal"]/total,
        "busy_percent_one_core": 100*busy/clock_ticks/window,
        "capacity_cpu_equivalents": total/clock_ticks/window,
    }
    for key, value in expected.items():
        actual = finite(record.get(key), key)
        require(math.isclose(actual, value, rel_tol=1e-7, abs_tol=1e-7),
                f"host {key} disagrees with raw tick accounting")
    # Accounting is quantized to ticks; allow two ticks per CPU around the
    # observed interval, but do not accept impossible fabricated capacity.
    require(expected["capacity_cpu_equivalents"] <=
            online_count + 2*online_count/clock_ticks/window + .1,
            "host tick capacity exceeds visible CPU set")
    return {"elapsed_s": elapsed, "window_s": window, "ids": tuple(ids),
            "tick_total": total, "tick_busy": busy, "tick_iowait": ticks["iowait"],
            "tick_steal": ticks["steal"], "tick_idle": ticks["idle"], **expected}


def nearest_rank_95(values):
    ordered = sorted(values)
    return ordered[math.ceil(.95*len(ordered))-1]


def phase_context(rows, *, start, end, cadence, online_count, clock_ticks, expected_ids=None):
    verified = []
    missing = 0
    previous_end = start
    for row in rows:
        host = row.get("host_cpu")
        if host is None:
            missing += 1
            continue
        require(isinstance(host, dict), "invalid host CPU record")
        if host.get("status") == "unavailable":
            require(host.get("source") == "proc_stat" and isinstance(host.get("reason"), str)
                    and bool(host["reason"]), "unavailable host context has no source/reason")
            require(not any(key in host for key in ("busy_percent", "busy_percent_one_core",
                                                    "delta_ticks", "total_ticks")),
                    "unavailable host window contains fake numeric measurement")
            missing += 1
            continue
        window = verify_window(host, start=start, end=end, previous_end=previous_end,
                               cadence=cadence, online_count=online_count, clock_ticks=clock_ticks)
        ids = window["ids"]
        if expected_ids is None:
            expected_ids = ids
        require(expected_ids == ids, "host visible CPU set changed")
        verified.append(window)
        previous_end = window["elapsed_s"]
    coverage = sum(window["window_s"] for window in verified)
    duration = end-start
    require(len(verified) >= 2 and coverage >= .7*duration,
            "insufficient host CPU measurement coverage")
    ticks = sum(window["tick_total"] for window in verified)
    busy_ticks = sum(window["tick_busy"] for window in verified)
    contextual = {
        "sample_count": len(verified), "unavailable_windows": missing,
        "covered_seconds": coverage, "phase_seconds": duration,
        "host_busy_mean_pct": 100*busy_ticks/ticks,
        "host_busy_p95_pct": nearest_rank_95([window["busy_percent"] for window in verified]),
        "host_busy_one_core_mean_pct": 100*busy_ticks/clock_ticks/coverage,
        "host_idle_mean_pct": 100*sum(window["tick_idle"] for window in verified)/ticks,
        "host_iowait_mean_pct": 100*sum(window["tick_iowait"] for window in verified)/ticks,
        "host_steal_mean_pct": 100*sum(window["tick_steal"] for window in verified)/ticks,
        "accounted_cpu_capacity_mean": ticks/clock_ticks/coverage,
    }
    return contextual, expected_ids


def host_context(arm, environment, protocol):
    """Return optional verified context; never change the Worker arm gate."""
    try:
        online, clock = environment_context(environment)
        per_phase, ids = {}, None
        for phase in PHASES:
            boundary = arm["phase_boundaries_s"][phase]
            rows = [row for row in arm["samples"] if row["phase"] == phase]
            per_phase[phase], ids = phase_context(
                rows, start=boundary[0], end=boundary[1],
                cadence=protocol["sample_interval_s"], online_count=online,
                clock_ticks=clock, expected_ids=ids)
    except (HostContextError, KeyError, TypeError, OverflowError, ZeroDivisionError) as error:
        return {"status": "unavailable", "reason": str(error), "metrics": {}}
    return {"status": "available", "scope": "proc_stat_visible_cpu_set",
            "online_cpu_ids": list(ids), "metrics": per_phase,
            "interpretation": "All activity visible to procfs; not isolated eBPF or Worker CPU."}


HOST_METRICS = ("host_busy_mean_pct", "host_busy_p95_pct", "host_busy_one_core_mean_pct",
                "host_idle_mean_pct", "host_iowait_mean_pct", "host_steal_mean_pct",
                "accounted_cpu_capacity_mean")


def paired_context(adaptive, always):
    """Compare only a matched, stable CPU visibility universe."""
    if adaptive.get("status") != "available" or always.get("status") != "available":
        return {"accepted": False, "reason": "one or both arms lack verified host CPU context"}
    if adaptive["online_cpu_ids"] != always["online_cpu_ids"]:
        return {"accepted": False, "reason": "host visible CPU sets differ between arms"}
    deltas = {}
    for phase in PHASES:
        a, b = adaptive["metrics"][phase], always["metrics"][phase]
        cap_a, cap_b = a["accounted_cpu_capacity_mean"], b["accounted_cpu_capacity_mean"]
        # Stable online IDs alone are not enough if procfs accounting capacity
        # differs materially across the two arms.
        if abs(cap_a-cap_b) > max(.1, .1*max(cap_a, cap_b)):
            return {"accepted": False, "reason": f"{phase}: host accounted capacity differs"}
        deltas[phase] = {metric: a[metric] - b[metric] for metric in HOST_METRICS}
    return {"accepted": True, "adaptive_minus_always_on": deltas,
            "interpretation": "Contextual visible-host difference; not isolated BPF CPU overhead."}


def summarize_context_pairs(pairs):
    accepted = [item for item in pairs if item.get("host_context", {}).get("accepted")]
    if not accepted:
        return {}
    return {
        "accepted_pairs": [item["pair"] for item in accepted],
        "phases": {
            phase: {
                metric: {
                    "paired_deltas": values,
                    "median": statistics.median(values),
                    "min": min(values), "max": max(values),
                }
                for metric in HOST_METRICS
                for values in [[item["host_context"]["adaptive_minus_always_on"][phase][metric]
                                for item in accepted]]
            }
            for phase in PHASES
        },
        "interpretation": "Other processes and kernel activity contribute to host CPU context. "
                          "These are paired descriptions, not causal BPF savings."
    }
