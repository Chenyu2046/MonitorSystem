# Supplementary visible CPU context

Worker process CPU/RSS remains the primary measured outcome of the matched probe experiment. A diagnostic BPF program may execute in other process or interrupt contexts; the Worker process CPU counter therefore does **not** measure the total cost of kernel probe execution. Visible aggregate CPU accounting from Linux `/proc/stat` provides additional background/workload context, not attribution or proof of total eBPF cost. Host-level variation can justify caution about the paired comparison, but should not be called a measured probe-only improvement.

## Accounting and windows

For each measured process sample, the runner attempts an independent host snapshot interval inside the same phase, using the midpoint of monotonic timestamps bracketing each `/proc/stat` read. Both cumulative aggregate and per-CPU rows are parsed. If the visible online CPU set changes, any cumulative counter decreases (including iowait), time is nonpositive, capacity ticks are zero, guest accounting is inconsistent, or a read fails, the corresponding host window is explicitly unavailable. A failed read is not bridged by a longer window: the following read establishes a fresh baseline. A contextual sampling failure does not convert an invalid Worker arm into a valid one or change the primary Worker measurements.

Linux reports the `guest` counter within `user` and `guest_nice` within `nice`. Compute total capacity from **only** the first eight fields:

```
total = user + nice + system + idle + iowait + irq + softirq + steal
busy  = user + nice + system + irq + softirq
```

All terms here are deltas, in `CLK_TCK` units. `busy_percent = 100 * busy / total`; idle, I/O wait and steal are shown as their own shares of the same capacity and the four categories sum to 100%. I/O wait and steal are not treated as CPU execution. `busy_percent_one_core = 100 * busy / CLK_TCK / wall_seconds` is analogous to the primary process CPU convention and can exceed 100% across multiple CPUs. `capacity_cpu_equivalents = total / CLK_TCK / wall_seconds` describes observed accounting capacity, not a guaranteed CPU allocation. These shares reflect the CPU set visible through procfs; it may differ from process affinity, cgroup limits or physical-machine capacity. Endpoint CPU-set checks do not detect hotplug that occurs and reverses entirely between snapshots.

The environment context separately records visible `/proc/stat` CPU count and a best-effort cgroup-v2 CPU bandwidth upper bound (`cpu.max`, taking the tightest visible ancestor quota/period ratio). `cpu_quota_status=unavailable` is never treated as unlimited. `unlimited` means no finite quota found along the **visible** supported hierarchy, not proof that systems outside the mount namespace impose no limit. Affinity (eligible logical CPUs), quota (maximum bandwidth) and measured capacity (ticks delivered) are different quantities. No cgroup path, host identifier or unrelated process record is retained.

## Additional evidence

Each existing `samples[]` row contains `host_cpu`:

- Success: `status=ok`, `source=proc_stat`, `elapsed_s` (end relative to the arm origin), `window_s`, `online_cpu_ids`, `online_cpu_count`, raw `delta_ticks` (all ten fields), `total_ticks`, `busy_percent`, `idle_percent`, `iowait_percent`, `steal_percent`, `busy_percent_one_core` and `capacity_cpu_equivalents`.
- Unavailable: only `status=unavailable`, `source=proc_stat`, and a stable `reason` code. A missing/invalid host window is not a numeric zero or a reason to invent evidence.

The independent report can derive the context metrics again from raw ticks, verify phase boundaries and sufficient host-window coverage, and compare visible CPU exposure across the valid paired arms. Keep absent or inadequate context separate rather than treating it as comparable. Under no circumstance conflate aggregate host busy CPU with per-probe or Worker process CPU.

Tests include deterministic negative controls and actual unprivileged reads of local `/proc/stat` and the test process's own Linux accounting counters. They validate the measurement mechanics, not an eBPF attachment or production overhead result.
