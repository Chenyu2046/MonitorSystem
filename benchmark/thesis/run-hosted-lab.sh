#!/usr/bin/env bash
# One ephemeral, authorized GitHub-hosted VM. No external test targets or model API.
set -Eeuo pipefail
umask 077
out="$RUNNER_TEMP/kernscope-thesis"
pub="$RUNNER_TEMP/kernscope-thesis-publish"
work="$RUNNER_TEMP/kernscope-scratch"
mkdir -p "$out" "$pub" "$work"
ai_stage="${KERNSCOPE_HOSTED_AI_STAGE:-0}"
if [[ "$ai_stage" = 1 ]]; then
  # Stage one live local CPU incident for a later, separately authorized step.
  # No API key or model access belongs in this process.
  test -z "${DEEPSEEK_API_KEY:-}"
  mkdir -m 0700 "$RUNNER_TEMP/kernscope-ai-stage"
  scenarios=(cpu)
else
  scenarios=(normal cpu memory disk network)
fi
compose=(docker compose -p kernscope-thesis-ci -f docker-compose.benchmark.yml -f "$RUNNER_TEMP/kernscope-thesis-db.yml")
cat > "$RUNNER_TEMP/kernscope-thesis-db.yml" <<'YAML'
services:
  mysql:
    ports: ['127.0.0.1:3306:3306']
    healthcheck:
      test: ['CMD', 'mysql', '--host=127.0.0.1', '--user=benchmark', '--password=benchmark_only_password', 'monitor_db', '-e', 'SELECT COUNT(*) FROM server_performance']
      start_period: 30s
YAML
stop_worker() {
  if test -s "$work/worker.pid"; then
    sudo -n kill -TERM "$(sudo -n cat "$work/worker.pid")" 2>/dev/null || true
    if [[ -n "${worker_job:-}" ]]; then wait "$worker_job" || true; fi
    rm -f "$work/worker.pid"
  fi
}
stop_manager() {
  if [[ -n "${manager_job:-}" ]]; then kill "$manager_job" 2>/dev/null || true; wait "$manager_job" || true; fi
  if [[ -n "${dash_job:-}" ]]; then kill "$dash_job" 2>/dev/null || true; wait "$dash_job" || true; fi
}
cleanup() {
  set +e
  stop_worker
  stop_manager
  if [[ -n "${iperf_job:-}" ]]; then sudo -n kill -TERM "$iperf_job" 2>/dev/null || true; fi
  sudo -n ip netns del kscope-peer 2>/dev/null
  sudo -n ip link del ks-lab-host 2>/dev/null
  "${compose[@]}" down --volumes >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'exit 130' INT TERM
echo "This is a single GitHub-hosted VM; its isolated veth peer is not a second host." | tee "$out/scope.txt"
git rev-parse HEAD > "$out/commit.txt"
python3 benchmark/thesis/preflight.py --role worker --require-network --out "$out/worker-host.json" || true
python3 benchmark/thesis/preflight.py --role manager --require-network --out "$out/manager-host.json" || true
{ date -u --iso-8601=seconds; lscpu; free -b; lsblk -o NAME,TYPE,SIZE,ROTA,FSTYPE; uname -srvmo; } > "$out/runner.txt"
# Freeze these criteria before collecting data.
cat > "$out/preregistered.txt" <<'EOF'
Diagnostic windows: normal 50/30/50 s; cpu 60/45/95 s; memory/disk/network 50/30/55 s.
Lab Manager config: HEALTH_MIN_HISTORY_SEC=30 (production default 300s); default 30 minimum samples is unchanged. This compares the statistic in its ready state on a short runner, not production cold-start behavior.
Static: CPU >=80%, memory >=85%, disk >=90%, network >=90000 KiB/s. Statistical: anomaly >=0.7. Guard: 1s.
Expected classes: CPU_SATURATION, MEMORY_PRESSURE, DISK_IO_SATURATION, NETWORK_STACK_PRESSURE.
Tests intentionally limit faults: CPU <=4 Worker stressors; memory <=2048 MiB; scratch fio 64 MiB and queue depth 1; TCP <=100 Mbps into an isolated veth namespace, no external peer.
A/B: 3 paired repetitions, alternating order, each arm independently restarts Worker and uses always-on or adaptive without stack profiling; 12s warmup, workload 18/25/15s, same 1s sampling. The idle comparison uses the pre-load baseline; the cpu comparison includes only rows whose stress process is alive.
Any missed threshold/state/root cause is a result, not a reason to erase or change the thresholds in this run.
EOF
if systemctl is-active --quiet mysql.service; then sudo systemctl stop mysql.service; fi
"${compose[@]}" up -d --wait --wait-timeout 120 mysql
mysql_exec() { "${compose[@]}" exec -T -e MYSQL_PWD=benchmark_only_password mysql mysql -ubenchmark -N monitor_db -e "$1"; }
mysql_exec 'SELECT VERSION();' > "$out/mysql-version.txt"
npm --prefix web_dashboard_example ci --ignore-scripts
# The rebooted Manager starts with fresh in-memory detector state for each diagnosis trial.
start_manager() {
  local trial=$1
  HEALTH_MIN_HISTORY_SEC=30 MONITOR_MYSQL_HOST=127.0.0.1 MONITOR_MYSQL_USER=benchmark \
    MONITOR_MYSQL_PASSWORD=benchmark_only_password MONITOR_MYSQL_DATABASE=monitor_db \
    ./build-hosted/manager/manager 127.0.0.1:50051 > "$out/$trial-manager.log" 2>&1 &
  manager_job=$!
  env -u DEEPSEEK_API_KEY HOST=127.0.0.1 PORT=3000 MANAGER_ADDRESS=127.0.0.1:50051 \
    node web_dashboard_example/server.js > "$out/$trial-dashboard.log" 2>&1 &
  dash_job=$!
  timeout 18 bash -c 'until curl -fsS http://127.0.0.1:3000/api/overview >/dev/null 2>&1; do sleep 1; done'
}
start_worker() {
  local log=$1 mode=$2 disable=$3
  rm -f "$work/worker.pid"
  sudo -n env KERNSCOPE_PROBE_MODE="$mode" KERNSCOPE_DIAGNOSTIC_LOG=1 MONITOR_PERF_TRACE=1 \
    KERNSCOPE_NORMAL_INTERVAL_MS=1000 KERNSCOPE_SUSPECT_INTERVAL_MS=1000 \
    KERNSCOPE_DIAGNOSTIC_INTERVAL_MS=1000 KERNSCOPE_BENCH_DISABLE_STACK_PROFILING="$disable" \
    timeout --signal=TERM --kill-after=5 245 bash -c 'echo $$ > "$1"; shift; exec "$@"' \
    worker "$work/worker.pid" ./build-hosted/worker/worker 127.0.0.1:50051 1 > "$log" 2>&1 &
  worker_job=$!
  for i in {1..50}; do
    if test -s "$work/worker.pid" && sudo -n kill -0 "$(sudo -n cat "$work/worker.pid")" 2>/dev/null; then return; fi
    sleep 0.2
  done
  return 1
}
create_network() {
  sudo -n ip netns add kscope-peer
  sudo -n ip link add ks-lab-host type veth peer name ks-lab-peer
  sudo -n ip link set ks-lab-peer netns kscope-peer
  sudo -n ip addr add 10.247.230.1/30 dev ks-lab-host
  sudo -n ip link set ks-lab-host up
  sudo -n ip -n kscope-peer addr add 10.247.230.2/30 dev ks-lab-peer
  sudo -n ip -n kscope-peer link set ks-lab-peer up
  sudo -n ip netns exec kscope-peer timeout 180 iperf3 -s -1 -B 10.247.230.2 -p 5201 > "$out/network-peer.log" 2>&1 &
  iperf_job=$!
  for i in {1..15}; do
    if sudo -n ip netns exec kscope-peer ss -ltn | grep -q ':5201'; then return; fi
    sleep .3
  done
  return 1
}
declare -A roots=([cpu]=CPU_SATURATION [memory]=MEMORY_PRESSURE [disk]=DISK_IO_SATURATION [network]=NETWORK_STACK_PRESSURE)
declare -A trigger=([cpu]=cpu_percent [memory]=mem_used_percent [disk]=disk_util_percent [network]=net_tx_kib_s)
printf 'trial\tworkload_exit\treport_exit\n' > "$out/status.tsv"
for case in "${scenarios[@]}"; do
  trial="fault-$case"
  options=() bounds=(--baseline 50 --fault 30 --recovery 55)
  case "$case" in
    normal) bounds=(--baseline 50 --fault 30 --recovery 50);;
    cpu) options=(--cpu-workers "$(nproc | awk '{print ($1<4?$1:4)}')"); bounds=(--baseline 60 --fault 45 --recovery 95);;
    memory) options=(--memory-mib 2048);;
    disk) options=(--fio-dir "$work" --fio-mib 64);;
    network)
      if ! create_network; then printf '%s\tSKIP\tprivate_namespace_unavailable\n' "$trial" >> "$out/status.tsv"; continue; fi
      options=(--iperf-peer 10.247.230.2 --iperf-mbps 100);;
  esac
  start_manager "$trial"
  start_worker "$out/$trial-worker.log" adaptive 0
  pid="$(sudo -n cat "$work/worker.pid")"
  w=0; r=NA
  python3 benchmark/thesis/workload.py --lab --scenario "$case" --mode adaptive --worker-pid "$pid" \
    "${bounds[@]}" "${options[@]}" --out "$out/$trial" > "$out/$trial-workload.log" 2>&1 || w=$?
  sleep 3
  server="$(mysql_exec 'SELECT server_name FROM server_performance ORDER BY id DESC LIMIT 1;' | head -n 1)"
  if [[ "$w" = 0 && -n "$server" ]]; then
    expected=()
    if [[ "$case" != normal ]]; then expected=(--expected-root "${roots[$case]}"); fi
    r=0
    python3 benchmark/thesis/report.py --run "$out/$trial" --worker-log "$out/$trial-worker.log" \
      --host "$server" --cpu 80 --memory 85 --disk 90 --net-kib-s 90000 --anomaly .7 \
      "${expected[@]}" > "$out/$trial-report.log" 2>&1 || r=$?
    if [[ "$case" != normal && -f "$out/$trial/diagnosis/summary.json" ]]; then
      mkdir -p "$out/$trial/ai-candidates"
      kv="$out/$trial/ai-candidates"
      python3 - "$out/$trial" <<'PY' > "$kv/incident-ids.txt"
import json, sys
from pathlib import Path
p = Path(sys.argv[1]) / "diagnosis" / "summary.json"
for ident in json.loads(p.read_text()).get("incident_ids", []):
    print(ident)
PY
      while IFS= read -r ident; do
        encoded="$(python3 -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1],safe=""))' "$ident")"
        python3 benchmark/thesis/threshold_alert.py --run "$out/$trial" --incident-id "$ident" \
          --metric "${trigger[$case]}" --out "$kv/threshold-$encoded.json" >> "$kv/status.log" 2>&1 || true
        curl -fsS --get --data-urlencode "server_name=$server" "http://127.0.0.1:3000/api/incidents/$encoded" \
          -o "$kv/incident-$encoded.json" 2>>"$kv/status.log" || true
      done < "$kv/incident-ids.txt"
    fi
  fi
  stop_worker
  if [[ "$ai_stage" = 1 ]]; then
    test "$w" = 0 && test "$r" = 0 || exit 3
    # Only one prepared candidate directory, same VM and still-running Manager.
    touch "$RUNNER_TEMP/kernscope-ai-stage/ready"
    for ((wait_i=0; wait_i<320; wait_i++)); do
      if [[ -f "$RUNNER_TEMP/kernscope-ai-stage/done" ]]; then exit 0; fi
      sleep 1
    done
    exit 4
  fi
  stop_manager
  if [[ "$case" = network ]]; then sudo -n ip netns del kscope-peer || true; sudo -n ip link del ks-lab-host 2>/dev/null || true; fi
  printf '%s\t%s\t%s\n' "$trial" "$w" "$r" | tee -a "$out/status.tsv"
done
start_manager overhead
for rep in 1 2 3; do
  order=(adaptive always-on)
  if ((rep % 2 == 0)); then order=(always-on adaptive); fi
  for mode in "${order[@]}"; do
    trial="ab-$rep-$mode"
    start_worker "$out/$trial-worker.log" "$mode" 1
    sleep 12
    pid="$(sudo -n cat "$work/worker.pid")"
    w=0
    python3 benchmark/thesis/workload.py --lab --scenario cpu --mode "$mode" --worker-pid "$pid" \
      --baseline 18 --fault 25 --recovery 15 --cpu-workers 2 --out "$out/$trial" > "$out/$trial-workload.log" 2>&1 || w=$?
    stop_worker
    r=0
    if [[ "$mode" = always-on ]]; then
      for probe in TCP BLOCK_IO SCHEDULER; do
        if ! grep -q "probe=$probe event=attached" "$out/$trial-worker.log"; then r=2; fi
      done
    fi
    printf '%s\t%s\t%s\n' "$trial" "$w" "$r" | tee -a "$out/status.tsv"
  done
done
# Produce a report entirely from recorded /proc rows, restricted to real clean baseline
# and samples known to overlap the live stress process. Do not interpret application rows
# from an arm without successful Worker liveness and the required attachment evidence.
python3 - "$out" <<'PY'
from pathlib import Path
import csv, json, math, statistics, sys
root = Path(sys.argv[1])
status = dict((x['trial'], (x['workload_exit'], x['report_exit'])) for x in csv.DictReader((root/'status.tsv').open(), delimiter='\t'))
out = []
for folder in sorted(root.glob('ab-*')):
    if not folder.is_dir() or status.get(folder.name) != ('0','0'):
        continue
    rep, policy = folder.name.split('-',2)[1:]
    rows = list(csv.DictReader((folder/'worker.csv').open()))
    for phase in ('baseline','fault'):
        these = [r for r in rows if r['phase'] == phase and (phase != 'fault' or r['fault_process_alive'].lower() in ('true','1'))]
        if not these:
            continue
        entry = dict(repetition=int(rep),mode=policy,condition='idle' if phase=='baseline' else 'cpu-stress-ng',samples=len(these))
        for key in ('cpu_percent_one_core','rss_mib'):
            a = sorted(float(r[key]) for r in these)
            entry[f'{key}_mean'] = statistics.mean(a)
            entry[f'{key}_p95'] = a[math.ceil(.95*len(a))-1]
        out.append(entry)
if out:
    with (root/'overhead.csv').open('w', newline='') as f:
        w = csv.DictWriter(f, fieldnames=out[0])
        w.writeheader()
        w.writerows(out)
with (root/'overview.json').open('w') as f:
    json.dump(dict(overhead=out,trials=status),f,indent=2)
print(f'Valid A/B phase records: {len(out)}/12')
PY
