#!/usr/bin/env bash
# Authorized test-only localhost suite for one ephemeral GitHub VM.
set -Eeuo pipefail
umask 077
root="$PWD"
temp="$RUNNER_TEMP"
out="$temp/probe-ab-raw"
mkdir -p "$out"
compose=(docker compose -p kernscope-probe-revision -f docker-compose.benchmark.yml -f "$temp/probe-db.yml")
cat > "$temp/probe-db.yml" <<'YAML'
services:
  mysql:
    ports: ['127.0.0.1:3306:3306']
    healthcheck:
      test: ['CMD', 'mysql', '--host=127.0.0.1', '--user=benchmark', '--password=benchmark_only_password', 'monitor_db', '-e', 'SELECT COUNT(*) FROM server_performance']
      start_period: 30s
YAML
stop_arm() {
  if test -s "$temp/probe-ab-pid"; then
    sudo -n kill -TERM "$(sudo -n cat "$temp/probe-ab-pid")" 2>/dev/null || true
    if [[ -n "${worker_job:-}" ]]; then wait "$worker_job" || true; fi
    rm -f "$temp/probe-ab-pid"
  fi
  if [[ -n "${manager_job:-}" ]]; then kill "$manager_job" 2>/dev/null || true; wait "$manager_job" || true; manager_job=; fi
}
cleanup() { set +e; stop_arm; "${compose[@]}" down --volumes >/dev/null 2>&1; }
trap cleanup EXIT
trap 'exit 130' INT TERM
if systemctl is-active --quiet mysql.service; then sudo systemctl stop mysql.service; fi
"${compose[@]}" up -d --wait --wait-timeout 120 mysql
mysql() { "${compose[@]}" exec -T -e MYSQL_PWD=benchmark_only_password mysql mysql -ubenchmark -N monitor_db -e "$1"; }
{
  uname -srvmo; lscpu; free -b; lsblk -o NAME,TYPE,SIZE,ROTA,FSTYPE; gcc --version; fio --version;
  mysql 'SELECT VERSION();'; git rev-parse HEAD; git -C "$temp/probe-baseline" rev-parse HEAD
} > "$out/environment.txt"
workers="$(nproc | awk '{print ($1<4?$1:4)}')"
cat > "$out/protocol.txt" <<EOF
Single authorized GitHub VM. Same compiled eBPF objects and Manager binary; Worker baseline and fixed source revisions independently compiled in Release on this same VM. One live Worker at a time; stack profiling disabled in every arm to isolate standard probes. Fresh Worker and Manager per arm; same local MySQL. 3 repetitions per combination, with counterbalanced order; ~8s initial warm-up followed by 18s idle baseline, 25s CPU loading (stress-ng --cpu $workers), and 12s recovery. Sampling intervals 1s. We compare old/fixed adaptive first; always-on as a control. This short same-VM run does not estimate production or cross-host overhead; do not pool sample windows as independent experimental units. All invalid arms and reasons retained.
EOF
echo -e 'rep\trevision\tmode\tworkload_exit\tattachment_check\tdb_rows' > "$out/status.tsv"
for rep in 1 2 3; do
  case "$rep" in
    1) order=(baseline:adaptive fixed:adaptive fixed:always-on baseline:always-on);;
    2) order=(fixed:always-on baseline:always-on baseline:adaptive fixed:adaptive);;
    3) order=(fixed:adaptive baseline:adaptive baseline:always-on fixed:always-on);;
  esac
  for arm in "${order[@]}"; do
    revision="${arm%:*}"; mode="${arm#*:}"; label="$rep-$revision-$mode"
    worker="$temp/build-$revision/worker/worker"
    mysql 'TRUNCATE TABLE server_performance'
    HEALTH_MIN_HISTORY_SEC=30 MONITOR_MYSQL_HOST=127.0.0.1 MONITOR_MYSQL_USER=benchmark \
      MONITOR_MYSQL_PASSWORD=benchmark_only_password MONITOR_MYSQL_DATABASE=monitor_db \
      "$temp/build-fixed/manager/manager" 127.0.0.1:50051 > "$out/$label-manager.log" 2>&1 &
    manager_job=$!
    timeout 15 bash -c 'until (: >/dev/tcp/127.0.0.1/50051) 2>/dev/null; do sleep 1; done'
    sudo -n env KERNSCOPE_PROBE_MODE="$mode" KERNSCOPE_DIAGNOSTIC_LOG=1 \
      KERNSCOPE_NORMAL_INTERVAL_MS=1000 KERNSCOPE_SUSPECT_INTERVAL_MS=1000 \
      KERNSCOPE_DIAGNOSTIC_INTERVAL_MS=1000 KERNSCOPE_BENCH_DISABLE_STACK_PROFILING=1 \
      KERNSCOPE_EBPF_OBJECT_DIR="$root/worker/src/ebpf/.output" \
      timeout --signal=TERM --kill-after=5 95 bash -c 'echo $$ > "$1"; shift; exec "$@"' \
      worker "$temp/probe-ab-pid" "$worker" 127.0.0.1:50051 1 > "$out/$label-worker.log" 2>&1 &
    worker_job=$!
    sleep 8
    w=0; a=ok; rows=0
    if test -s "$temp/probe-ab-pid"; then
      pid="$(sudo -n cat "$temp/probe-ab-pid")"
      python3 benchmark/thesis/workload.py --lab --scenario cpu --mode "$mode" --worker-pid "$pid" \
        --baseline 18 --fault 25 --recovery 12 --cpu-workers "$workers" --out "$out/$label" \
        > "$out/$label-workload.log" 2>&1 || w=$?
      sleep 2
    else
      w=no-live-pid
    fi
    rows="$(mysql 'SELECT COUNT(*) FROM server_performance' | tr -d '[:space:]')"
    stop_arm
    if [[ "$mode" = always-on ]]; then
      for probe in TCP BLOCK_IO SCHEDULER; do
        if ! grep -q "probe=$probe event=attached " "$out/$label-worker.log"; then a=missing-always-on-link; fi
      done
    fi
    if ((rows < 30)); then a=insufficient-db-samples; fi
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$rep" "$revision" "$mode" "$w" "$a" "$rows" | tee -a "$out/status.tsv"
  done
done
python3 - "$out" <<'PY'
import csv, itertools, json, math, statistics, sys
from pathlib import Path
p = Path(sys.argv[1])
status = list(csv.DictReader((p / 'status.tsv').open(), delimiter='\t'))
metrics = []
for v in status:
    key = '-'.join(v[k] for k in ('rep','revision','mode'))
    if v['workload_exit'] != '0' or v['attachment_check'] != 'ok':
        continue
    rows = list(csv.DictReader((p / key / 'worker.csv').open()))
    for phase in ('baseline','fault'):
        use = [r for r in rows if r['phase'] == phase and
               (phase != 'fault' or r['fault_process_alive'] == '1') and
               float(r['window_s']) >= .5]
        if not use:
            continue
        counts = {}
        for field in ('cpu_percent_one_core', 'rss_mib'):
            x = sorted(float(r[field]) for r in use)
            counts[field + '_mean'] = statistics.mean(x)
            counts[field + '_p95'] = x[math.ceil(.95 * len(x)) - 1]
        metrics.append(dict(rep=int(v['rep']), revision=v['revision'], mode=v['mode'],
                            phase=phase, samples=len(use), **counts))
if metrics:
    with (p / 'matched-windows.csv').open('w', newline='') as f:
        w = csv.DictWriter(f, fieldnames=metrics[0])
        w.writeheader(); w.writerows(metrics)
names = ['cpu_percent_one_core_mean','cpu_percent_one_core_p95','rss_mib_mean','rss_mib_p95']
summary = {}
for mode,phase in itertools.product(('adaptive','always-on'),('baseline','fault')):
    k = mode + ':' + phase
    arms = {v: {r['rep']:r for r in metrics if r['phase']==phase and r['mode']==mode
                and r['revision']==v} for v in ('baseline','fixed')}
    matched = sorted(arms['baseline'].keys() & arms['fixed'].keys())
    summary[k] = {
      'matched_reps':matched,
      'paired_fixed_minus_baseline':{n:[arms['fixed'][i][n]-arms['baseline'][i][n] for i in matched] for n in names},
      **{v:{n:statistics.median(arms[v][i][n] for i in matched) if matched else None for n in names} for v in arms}}
data = {'status':status,'windows':metrics,'summary':summary}
(p / 'comparison.json').write_text(json.dumps(data,indent=2)+'\n')
print('KERN_SCOPE_PROBE_REVISION_RESULTS '+json.dumps(data,separators=(',',':')))
PY
