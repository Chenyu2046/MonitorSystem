"""Linux process accounting for bounded probe experiments (no external deps)."""
from dataclasses import dataclass
import os
from pathlib import Path
import time


@dataclass(frozen=True)
class Snapshot:
    """One process identity and its cumulative Linux CPU tick/RSS counters."""

    timestamp_ns: int
    start_ticks: int
    cpu_ticks: int
    rss_pages: int


def parse_stat(raw, expected_pid, timestamp_ns):
    # proc(5): comm is parenthesized but may contain embedded spaces and `)`.
    first = raw.index(" (")
    last = raw.rindex(")")
    if int(raw[:first]) != expected_pid or last <= first:
        raise ValueError("unexpected process stat identity")
    fields = raw[last + 1:].split()
    if len(fields) < 22 or fields[0] in {"Z", "X", "x"}:
        raise ValueError("process no longer live or incomplete stat")
    user_ticks, sys_ticks = int(fields[11]), int(fields[12])
    start_ticks, rss_pages = int(fields[19]), int(fields[21])
    if min(user_ticks, sys_ticks, start_ticks, rss_pages) < 0:
        raise ValueError("negative counters in process stat")
    return Snapshot(timestamp_ns, start_ticks, user_ticks + sys_ticks, rss_pages)


def snapshot(pid, proc_root=Path("/proc"), clock=time.monotonic_ns):
    if pid < 1:
        raise ValueError("require a positive PID")
    # Midpoint brackets the procfs read; never refer to wall-clock time.
    before = clock()
    raw = (proc_root / str(pid) / "stat").read_text(encoding="utf-8", errors="replace")
    after = clock()
    if after < before:
        raise ValueError("monotonic clock moved backwards")
    return parse_stat(raw, pid, (before + after) // 2)


def delta(previous, current, ticks_per_second=None, page_size=None):
    """Return the one-core CPU percentage and endpoint RSS for this window.

    CPU percent can legitimately exceed 100 when multiple threads execute
    concurrently. RSS includes shared resident pages; it is not PSS or USS.
    Never clamp a process counter reset, PID reuse, or zero interval to zero.
    """
    ticks_per_second = os.sysconf("SC_CLK_TCK") if ticks_per_second is None else ticks_per_second
    page_size = os.sysconf("SC_PAGE_SIZE") if page_size is None else page_size
    if ticks_per_second <= 0 or page_size <= 0:
        raise ValueError("invalid kernel accounting units")
    if previous.start_ticks != current.start_ticks:
        raise ValueError("process identity changed during sample")
    if current.cpu_ticks < previous.cpu_ticks:
        raise ValueError("cumulative CPU counter decreased")
    elapsed_s = (current.timestamp_ns - previous.timestamp_ns) / 1e9
    if elapsed_s <= 0:
        raise ValueError("nonpositive observation window")
    return {
        "window_s": elapsed_s,
        "cpu_percent_one_core": 100.0 * (current.cpu_ticks - previous.cpu_ticks) / ticks_per_second / elapsed_s,
        "rss_mib": current.rss_pages * page_size / (1024 * 1024),
    }
