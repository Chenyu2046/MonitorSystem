#!/usr/bin/env bash
# Dedicated hosted CI VM only; both traffic endpoints are local to this job.
set -Eeuo pipefail
umask 077
cd "$(git rev-parse --show-toplevel)"
out="$PWD/.single-host-evidence"
mkdir -p "$out"
date -u +%FT%TZ > "$out/start-utc.txt"
git rev-parse HEAD > "$out/commit.txt"
cp "$0" benchmark/thesis/single_host_link.py "$out/"
{
    uname -srvmo
    cat /etc/os-release
    lscpu
    free -m
    df -Th .
    lsblk -do NAME,TYPE,ROTA,SIZE
    nproc
} > "$out/environment.txt" 2>&1
ns=ks-link-client
server=10.253.231.1
client=10.253.231.2
ports=50051,5201
compose=(docker compose -p kernscope-link -f docker-compose.benchmark.yml -f "$RUNNER_TEMP/compose-link.yml")
unset GRPC_PROXY_EXP grpc_proxy http_proxy https_proxy HTTP_PROXY HTTPS_PROXY ALL_PROXY all_proxy
export NO_PROXY=127.0.0.1,localhost,"$server" no_proxy=127.0.0.1,localhost,"$server"
cleanup() {
    rc=$?
    trap - EXIT
    set +e
    docker inspect -f '{{.State.Status}}' "$("${compose[@]}" ps -q mysql)" >"$out/mysql-final-state.txt" 2>&1
    "${compose[@]}" logs --no-color --tail 80 mysql >"$out/mysql.log" 2>&1
    "${compose[@]}" down --volumes >/dev/null 2>&1
    sudo -n rmmod cpu_stat_collector softirq_collector 2>/dev/null
    sudo -n iptables -D INPUT '!' -i ks-veth-server -d "$server" -p tcp -m multiport --dports "$ports" -j REJECT 2>/dev/null
    sudo -n ip netns del "$ns" 2>/dev/null
    sudo -n ip link del ks-veth-server 2>/dev/null
    date -u +%FT%TZ > "$out/end-utc.txt"
    rm -f "$out/mysql-final-state.txt"  # noisy when MySQL never reached bootstrap
    # Public artifact: avoid copying ephemeral runner/container identifiers.
    for f in "$out"/real-worker*.log "$out"/mysql.log; do
        [[ -f "$f" ]] || continue
        sed -i -e "s/$(hostname | sed 's/[][\\.^$*]/\\\\&/g')/[RUNNER]/g" \
            -e 's/\b172\.[0-9]\{1,3\}\.[0-9]\{1,3\}\.[0-9]\{1,3\}\b/[DOCKER_IP]/g' "$f"
    done
    exit "$rc"
}
trap cleanup EXIT
sudo -n true
sudo -n ip netns add "$ns"
sudo -n ip link add ks-veth-server type veth peer name ks-veth-client
sudo -n ip link set ks-veth-client netns "$ns"
sudo -n ip addr add "$server/30" dev ks-veth-server
sudo -n ip link set ks-veth-server up
sudo -n ip -n "$ns" addr add "$client/30" dev ks-veth-client
sudo -n ip -n "$ns" link set ks-veth-client up
sudo -n ip -n "$ns" link set lo up
sudo -n iptables -I INPUT '!' -i ks-veth-server -d "$server" -p tcp -m multiport --dports "$ports" -j REJECT
sudo -n ip -n "$ns" route show >"$out/namespace-routes.txt"
test "$(sudo -n ip -n "$ns" route show default | wc -l)" = 0
sudo -n ip -n "$ns" link show >"$out/namespace-links.txt"
sudo -n ip -j addr show dev ks-veth-server >"$out/server-link.json"
ip -V >"$out/iproute-version.txt"
iperf3 --version >"$out/iperf-version.txt"
uid=$(id -u); gid=$(id -g)
export LINK_UID="$uid" LINK_GID="$gid"
ns_user=(sudo -n ip netns exec "$ns" setpriv "--reuid=$uid" "--regid=$gid" --clear-groups)
# Unthrottled one TCP stream, 4-second windows, sequential, VM-local only; no external target.
for i in 1 2 3; do
  for direction in forward reverse; do
    args=()
    [[ "$direction" = forward ]] || args+=(-R)
    python3 benchmark/thesis/single_host_link.py iperf --ns "$ns" --server "$server" \
        --client "$client" --out "$out" --id "$direction-$i" --direction "$direction"
  done
done
cat >"$RUNNER_TEMP/compose-link.yml" <<'YAML'
services:
  mysql:
    ports: ['127.0.0.1:3306:3306']
    healthcheck:
      test: ['CMD', 'mysql', '--host=127.0.0.1', '--user=benchmark', '--password=benchmark_only_password', 'monitor_db', '-e', 'SELECT COUNT(*) FROM server_performance']
      start_period: 30s
YAML
if systemctl is-active --quiet mysql.service; then sudo -n systemctl stop mysql.service; fi
"${compose[@]}" up -d --wait --wait-timeout 120 mysql
cid=$("${compose[@]}" ps -q mysql)
db_pid=$(docker inspect -f '{{.State.Pid}}' "$cid")
"${compose[@]}" exec -T -e MYSQL_PWD=benchmark_only_password mysql mysql -ubenchmark -N monitor_db -e 'SELECT VERSION()' >"$out/mysql-version.txt"
mod_result=unavailable
if { test -e "/lib/modules/$(uname -r)/build/Makefile" || sudo -n apt-get -y --no-install-recommends install "linux-headers-$(uname -r)"; } &&
   make -C worker/src/kmod -j2 &&
   sudo -n insmod worker/src/kmod/softirq_collector.ko &&
   sudo -n insmod worker/src/kmod/cpu_stat_collector.ko &&
   sudo -n udevadm settle --timeout=10 &&
   test -c /dev/cpu_softirq_monitor && test -c /dev/cpu_stat_monitor; then
    mod_result=ready
fi
python3 benchmark/thesis/single_host_link.py runs --out "$out" --ns "$ns" \
  --server "$server" --client "$client" --container "$cid" --db-pid "$db_pid" --devices "$mod_result"
