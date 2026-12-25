"""Owned per-CPU load generation with a finite, shared monotonic deadline."""
import os
from pathlib import Path
import select
import subprocess
import sys
import time

from proc_metrics import snapshot


def busy(cpu, start_ns, end_ns):
    if cpu not in os.sched_getaffinity(0) or not 0 < end_ns - start_ns <= 301 * 10**9:
        raise ValueError("invalid CPU or load deadline")
    if end_ns <= time.monotonic_ns():
        raise ValueError("missed workload deadline")
    os.sched_setaffinity(0, {cpu})
    print("READY", flush=True)
    while time.monotonic_ns() < start_ns:
        time.sleep(min(.02, max(0, (start_ns - time.monotonic_ns()) / 1e9)))
    # Stop even if the supervising runner is terminated unexpectedly.
    while time.monotonic_ns() < end_ns:
        # A bounded batch amortizes the monotonic system clock lookup.
        value = 0
        for i in range(2048):
            value ^= i * 7
    return 0


def stop_children(children):
    for child in children:
        if child.poll() is None:
            child.terminate()
    for child in children:
        try:
            child.wait(timeout=2)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait(timeout=2)
        if child.stdout:
            child.stdout.close()


class CpuLoad:
    def __init__(self, cpus, duration_s, env, setup_s=2):
        if not 1 <= len(cpus) <= 4 or len(set(cpus)) != len(cpus):
            raise ValueError("load requires 1–4 distinct allowed CPUs")
        if not 0 < duration_s <= 300 or not .1 <= setup_s <= 5:
            raise ValueError("invalid load duration or setup deadline")
        self.children = []
        self.cpus = list(cpus)
        self.start_ns = time.monotonic_ns() + int(setup_s * 1e9)
        self.end_ns = self.start_ns + int(duration_s * 1e9)
        try:
            for cpu in cpus:
                child = subprocess.Popen([sys.executable, str(Path(__file__).resolve()),
                                         str(cpu), str(self.start_ns), str(self.end_ns)],
                                         env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                         stderr=subprocess.DEVNULL, start_new_session=True)
                self.children.append(child)
            for child in self.children:
                remaining_s = (self.start_ns - time.monotonic_ns()) / 1e9
                if remaining_s <= 0 or not select.select([child.stdout], [], [], remaining_s)[0]:
                    raise RuntimeError("CPU load worker readiness deadline expired")
                if child.stdout.readline(16) != b"READY\n" or child.poll() is not None:
                    raise RuntimeError("CPU load worker failed readiness")
            if time.monotonic_ns() >= self.start_ns:
                raise RuntimeError("CPU load workers armed too late")
        except BaseException:
            stop_children(self.children)
            raise

    def alive(self):
        return all(c.poll() is None for c in self.children)

    def counters(self):
        return [snapshot(c.pid) for c in self.children]

    def stop(self):
        stop_children(self.children)


if __name__ == "__main__":
    if len(sys.argv) != 4:
        raise SystemExit("internal workload child: requires CPU START_NS END_NS")
    raise SystemExit(busy(*(int(x) for x in sys.argv[1:])))
