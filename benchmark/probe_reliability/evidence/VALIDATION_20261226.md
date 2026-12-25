# Local probe reliability acceptance, 2026-12-26 (UTC+8)

The source tested before adding this evidence record was local revision
`4be47b2cfee4dfc4c4c52afe33a0b9368b1bd071`, source tree
`7100bb83b2478e9f3b10a90c6b14fc2a4d3f0ee9`. The authenticated GitHub connector
may reconstruct commits with a different SHA; the tested source-tree
fingerprint is the content identity. This validation supplements, but does
not reuse as new results, the historical `bench/probe-incremental` trial.

## Actual local acceptance

| Gate | Result | Scope |
|---|---|---|
| Original baseline main Debug, eBPF/MySQL OFF | 12/12 CTest PASS | main `b5c7368f` |
| Integrated Debug, eBPF/MySQL OFF | 20/20 CTest PASS | Real Worker/Manager build, assertion-enabled |
| Integrated Release, eBPF ON, MySQL OFF | 20/20 CTest PASS | Real Worker/Manager build and libbpf 1.5-linked tests |
| Integrated Python experiment and report tests | 73 tests PASS | Process accounting and controlled negative cases; not live eBPF measurements |
| Six BPF C sources | 6/6 actual 64-bit eBPF ELF compiled | Clang 19, strict warnings; no privileged attach |
| Privileged regression executable | Built successfully | Not executed locally |
| Runtime lifecycle ASan+UBSan | PASS | Standalone test; LeakSanitizer disabled because sandbox restricts it |
| Actual experiment preflight | Exit 2, zero arms | Actual built binaries and three BPF object SHA-256 hashes; missing CPU and SoftIRQ character devices |
| Separate report verifier | Exit 2, zero accepted pairs | Fails closed on preflight blocker |

The attached [raw preflight](local-preflight-20261226.json) and
[verified report](local-preflight-verified-20261226.json) are actual output, not
unit-test fixtures. The [Debug CTest list](local-debug-ctest-20261226.txt) and
[Release/eBPF CTest list](local-release-ebpf-ctest-20261226.txt) contain the actual
test results, with only local filesystem prefixes removed.

## What is not established

The local cloud Linux container has no effective capabilities and no
`/sys/kernel/btf/vmlinux` file or installed KernScope character devices.
The preflight deliberately did not start a Worker, Manager, or workload.
A real attach/detach and the six matched live arms require the dedicated,
authorized hosted Linux VM described in the workflow and runner instructions.
The preflight provides **no CPU/RSS savings numbers**, and neither source
compilation nor fake-backend tests prove the full kernel data path or
production overhead. A hosted workflow that has not received a runner must
not be reported as passing.

## Main reliability changes

- Incremental desired-probe set reconciliation retains unchanged links;
  each failed probe has its own bounded retry schedule.
- BPF object/perf FD ownership is explicit; failed snapshots publish no
  partial data; hash walks are bounded and map ABI is checked.
- Profiling selects actual online CPU IDs and respects expiry; cooldown and
  recovery need the documented sample streak instead of stale counters.
- Diagnostic eBPF counters avoid replacing an existing per-CPU hash entry;
  block I/O counts only real read/write operations and closes latency on
  final request completion.
- TC filters are recorded and released by exact ownership, without a
  shell command or deleting shared qdiscs. The experiment halts if cleanup
  becomes uncertain.
- Manager excludes explicitly unavailable/invalid Probe evidence, validates
  units and finite values, and selects valid positive TCP evidence without
  depending on iteration order.
- The paired experiment records raw CPU ticks/RSS pages, workload CPU
  exposure, probe lifetime, RPC and artifact hashes. The separate verifier
  rejects mismatched, incomplete or degraded attempts rather than reporting
  a false saving.

All commits represent implementation, tests, or documentation changes. Some
small fixes are explicitly ported from the December historical branch; their
provenance is retained in commit messages rather than described as newly
discovered measurements.

Independent final review identified two additional acceptance gaps: sparse
Worker sampling could understate reported cost despite high procfs coverage, and
a failed netlink reply could leave an unknown TC filter identity. Both were
fixed before this final rerun. Observation and successful same-phase RPC
coverage now gate each phase (70% minimum, paired workload count difference
bounded), and every incomplete post-attach identity conservatively records
uncertain cleanup. The final Release build and both CTest configurations pass
20/20; the actual preflight remains correctly blocked by the two absent kernel
devices. Debug has no eBPF compilation unit for the TC native implementation.
