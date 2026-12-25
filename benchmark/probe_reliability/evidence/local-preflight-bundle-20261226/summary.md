# KernScope probe experiment report

- Complete study: False
- Accepted pairs: 0/3
- Status: `insufficient_complete_pairs`
- Direction: adaptive minus always-on (negative = lower).
- CPU: process CPU percent relative to one logical core; not host-total CPU.
- RSS: process resident memory, not kernel BPF map/link memory.
- p95: nearest-rank per-arm window statistic; paired medians use independent arms.
- Probe fraction: time-weighted share of the three standard probes attached.

## Paired results

No independently valid matched pairs. No performance comparison can be made.

## Visible host CPU context (supplementary)

No matched host CPU context with independently verified coverage. Worker-only metrics are not total host CPU cost.

## Preflight blockers

- missing_or_unreadable_kernel_device:cpu_stat_monitor
- missing_or_unreadable_kernel_device:cpu_softirq_monitor

## Excluded pairs

- Pair 1: adaptive: missing
- Pair 1: always-on: missing
- Pair 2: adaptive: missing
- Pair 2: always-on: missing
- Pair 3: adaptive: missing
- Pair 3: always-on: missing

## Limits

This report is descriptive for the recorded host, binaries, conditions and independent pairs only. It does not establish a universal CPU or RSS reduction.
A quiet adaptive arm is not valid unless real attachments and successful snapshot/RPC records are also observed under load, plus successful recovery.
