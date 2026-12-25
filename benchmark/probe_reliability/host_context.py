"""Minimal environment context for interpreting visible host CPU measurements."""
import math
from pathlib import Path, PurePosixPath

from host_metrics import HostUnavailable, snapshot


def parse_cpu_max(raw):
    fields = raw.split()
    if len(fields) != 2:
        raise ValueError("invalid cpu.max layout")
    period = int(fields[1])
    if period <= 0:
        raise ValueError("invalid CPU period")
    if fields[0] == "max":
        return None
    quota = int(fields[0])
    if quota <= 0:
        raise ValueError("invalid CPU quota")
    cores = quota / period
    if not math.isfinite(cores) or cores <= 0:
        raise ValueError("nonfinite CPU quota")
    return cores


def cgroup_cpu_quota(proc_cgroup=Path("/proc/self/cgroup"), root=Path("/sys/fs/cgroup")):
    """Best-effort cgroup-v2 CPU bandwidth upper bound along visible ancestors.

    Do not return cgroup paths, names, identifiers or unrelated process state.
    Affinity and quota are different constraints. Unavailable is not unlimited;
    a limit is a maximum CPU bandwidth, not an exclusive CPU reservation.
    """
    unknown = {"cpu_quota_status": "unavailable", "cpu_quota_cores": None}
    try:
        paths = [line[3:] for line in proc_cgroup.read_text(encoding="utf-8").splitlines() if line.startswith("0::")]
        if len(paths) != 1:
            return unknown  # not a supported unified cgroup-v2 view
        relative = PurePosixPath(paths[0])
        if not relative.is_absolute() or relative.anchor != "/" or ".." in relative.parts:
            return unknown
        base = root.resolve(strict=True)
        controllers = (base/"cgroup.controllers").read_text(encoding="ascii").split()
        if "cpu" not in controllers:
            return unknown
        directory = (base / relative.relative_to("/")).resolve(strict=True)
        if directory != base and base not in directory.parents:
            return unknown
        # The view may begin at a delegated subtree. Include the exposed root
        # limit if it has one; a true root has no cpu.max file by design.
        limits = []
        while True:
            try:
                limit = parse_cpu_max((directory / "cpu.max").read_text(encoding="ascii"))
            except FileNotFoundError:
                if directory != base:
                    return unknown
                limit = None
            if limit is not None:
                limits.append(limit)
            if directory == base:
                break
            directory = directory.parent
        return {"cpu_quota_status": "limited" if limits else "unlimited",
                "cpu_quota_cores": min(limits) if limits else None}
    except (OSError, RuntimeError, UnicodeError, ValueError, OverflowError):
        # The current mount/cgroup namespace may conceal controlling ancestors.
        return unknown


def environment_context():
    try:
        count = len(snapshot().per_cpu)
    except HostUnavailable:
        count = None
    return {"host_cpu_context_scope": "proc_stat_visible_cpu_set",
            "host_cpu_online_count": count, **cgroup_cpu_quota()}
