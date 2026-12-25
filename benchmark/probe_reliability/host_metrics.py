"""Supplementary visible-host CPU accounting; not Worker or BPF CPU attribution."""
from dataclasses import dataclass
import math
import os
from pathlib import Path
import re
import time


FIELDS = ("user", "nice", "system", "idle", "iowait", "irq", "softirq", "steal", "guest", "guest_nice")
CAPACITY_FIELDS = FIELDS[:8]
BUSY_FIELDS = ("user", "nice", "system", "irq", "softirq")
CPU_ROW = re.compile(r"cpu([0-9]+)?\Z")
MAX_KERNEL_COUNTER = (1 << 64) - 1
MAX_MONOTONIC_NS = (1 << 63) - 1


class HostUnavailable(ValueError):
    """Stable reason code suitable for sanitized contextual output."""


@dataclass(frozen=True)
class HostSnapshot:
    timestamp_ns: int
    aggregate: tuple
    per_cpu: tuple


def parse_stat(raw, timestamp_ns):
    """Parse modern Linux's ten CPU accounting counters and online CPU set.

    Per-CPU rows are retained in the in-memory snapshot to detect a reset that
    the aggregate could hide. Cumulative guest counters are subsets of user
    and nice respectively; they must never be added to total capacity again.
    """
    if type(timestamp_ns) is not int or not 0 <= timestamp_ns <= MAX_MONOTONIC_NS:
        raise HostUnavailable("invalid_monotonic_timestamp")
    aggregate = None
    per_cpu = {}
    for line in raw.splitlines():
        items = line.split()
        if not items or not items[0].startswith("cpu"):
            continue
        match = CPU_ROW.fullmatch(items[0])
        if not match or len(items) != len(FIELDS) + 1:
            raise HostUnavailable("unsupported_cpu_stat_layout")
        try:
            ticks = tuple(int(token) for token in items[1:])
        except ValueError:
            raise HostUnavailable("invalid_cpu_stat_counter") from None
        if any(not 0 <= tick <= MAX_KERNEL_COUNTER for tick in ticks) or ticks[8] > ticks[0] or ticks[9] > ticks[1]:
            raise HostUnavailable("invalid_cpu_stat_counter")
        if match[1] is None:
            if aggregate is not None:
                raise HostUnavailable("duplicate_cpu_stat_row")
            aggregate = ticks
        else:
            cpu = int(match[1])
            if cpu in per_cpu:
                raise HostUnavailable("duplicate_cpu_stat_row")
            per_cpu[cpu] = ticks
    if aggregate is None or not per_cpu:
        raise HostUnavailable("missing_cpu_stat_rows")
    return HostSnapshot(timestamp_ns, aggregate, tuple(sorted(per_cpu.items())))


def snapshot(path=Path("/proc/stat"), clock=time.monotonic_ns):
    begin = clock()
    try:
        raw = path.read_text(encoding="ascii")
    except (OSError, UnicodeError):
        raise HostUnavailable("proc_stat_unreadable") from None
    end = clock()
    if end < begin:
        raise HostUnavailable("invalid_monotonic_timestamp")
    return parse_stat(raw, (begin + end) // 2)


def counter_delta(before, after):
    if len(before) != len(FIELDS) or len(after) != len(FIELDS):
        raise HostUnavailable("unsupported_cpu_stat_layout")
    if any(type(tick) is not int or not 0 <= tick <= MAX_KERNEL_COUNTER for tick in (*before, *after)):
        raise HostUnavailable("invalid_cpu_stat_counter")
    diff = tuple(new - old for old, new in zip(before, after))
    # In Linux, iowait can decrease. A negative difference here is still not a
    # valid accounting interval; discard context instead of clamping to zero.
    if any(tick < 0 for tick in diff):
        raise HostUnavailable("cpu_stat_counter_decreased")
    if diff[8] > diff[0] or diff[9] > diff[1]:
        raise HostUnavailable("inconsistent_guest_cpu_accounting")
    return diff


def delta(previous, current, ticks_per_second=None):
    """Classify visible aggregate CPU capacity without double-counting guest.

    Busy is execution (user, nice, system, IRQ, softIRQ), including guest time
    already charged to user/nice. Iowait and steal are shown separately. This
    cannot attribute CPU to Worker, BPF programs or any other process.
    """
    ticks_per_second = os.sysconf("SC_CLK_TCK") if ticks_per_second is None else ticks_per_second
    if type(ticks_per_second) is not int or ticks_per_second <= 0:
        raise HostUnavailable("invalid_clock_ticks")
    if any(type(timestamp) is not int or not 0 <= timestamp <= MAX_MONOTONIC_NS
           for timestamp in (previous.timestamp_ns, current.timestamp_ns)):
        raise HostUnavailable("invalid_monotonic_timestamp")
    if current.timestamp_ns <= previous.timestamp_ns:
        raise HostUnavailable("nonpositive_host_window")
    old_cpus, new_cpus = dict(previous.per_cpu), dict(current.per_cpu)
    if not old_cpus or set(old_cpus) != set(new_cpus):
        raise HostUnavailable("visible_cpu_set_changed")
    for cpu in old_cpus:
        counter_delta(old_cpus[cpu], new_cpus[cpu])
    ticks = dict(zip(FIELDS, counter_delta(previous.aggregate, current.aggregate)))
    total = sum(ticks[key] for key in CAPACITY_FIELDS)
    if total <= 0:
        raise HostUnavailable("zero_host_capacity_ticks")
    busy = sum(ticks[key] for key in BUSY_FIELDS)
    duration = (current.timestamp_ns - previous.timestamp_ns) / 1e9
    result = {"status": "ok", "source": "proc_stat", "window_s": duration,
              "online_cpu_ids": sorted(new_cpus), "online_cpu_count": len(new_cpus),
              "delta_ticks": ticks, "total_ticks": total,
              "busy_percent": 100.0 * busy / total,
              "idle_percent": 100.0 * ticks["idle"] / total,
              "iowait_percent": 100.0 * ticks["iowait"] / total,
              "steal_percent": 100.0 * ticks["steal"] / total,
              "busy_percent_one_core": 100.0 * busy / ticks_per_second / duration,
              "capacity_cpu_equivalents": total / ticks_per_second / duration}
    if any(not math.isfinite(result[name]) for name in ("window_s", "busy_percent", "idle_percent",
            "iowait_percent", "steal_percent", "busy_percent_one_core", "capacity_cpu_equivalents")):
        raise HostUnavailable("nonfinite_host_cpu_metric")
    return result


def unavailable(reason):
    return {"status": "unavailable", "source": "proc_stat", "reason": reason}


class HostWindowTracker:
    """Context-only sampler that never spans a failed read or phase boundary."""

    def __init__(self, origin_ns, phase_start_ns, phase_end_ns, cadence_s=1, reader=snapshot):
        self.origin_ns = origin_ns
        self.phase_start_ns = phase_start_ns
        self.phase_end_ns = phase_end_ns
        self.cadence_s = cadence_s
        self.reader = reader
        self.previous, self.previous_error = self._read()

    def _read(self):
        try:
            return self.reader(), None
        except HostUnavailable as error:
            return None, str(error)

    def sample(self):
        old, old_error = self.previous, self.previous_error
        current, error = self._read()
        self.previous, self.previous_error = current, error
        if error is not None:
            return unavailable(error)
        if old is None:
            return unavailable(old_error or "host_baseline_unavailable")
        if old.timestamp_ns < self.phase_start_ns or current.timestamp_ns > self.phase_end_ns:
            return unavailable("host_window_crosses_phase_boundary")
        try:
            result = delta(old, current)
        except HostUnavailable as exc:
            return unavailable(str(exc))
        if not .5 * self.cadence_s <= result["window_s"] <= 2 * self.cadence_s:
            return unavailable("irregular_host_observation_window")
        result["elapsed_s"] = (current.timestamp_ns - self.origin_ns) / 1e9
        return result
