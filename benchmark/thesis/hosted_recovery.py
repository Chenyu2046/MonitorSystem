"""Bounded CI recovery trial. Only this job's loopback proxy/Compose DB are touched."""
import asyncio
import collections
import csv
import json
import os
import re
import sys
import time
import urllib.request
from pathlib import Path

OUT = Path(sys.argv[1])
TMP = Path(os.environ["RUNNER_TEMP"])
COMPOSE = ["docker", "compose", "-p", "kernscope-recovery",
           "-f", "docker-compose.benchmark.yml", "-f", str(TMP / "recovery-compose.yml")]
EVENTS = {}

def mark(name):
    stamp = time.time_ns() // 1_000_000
    EVENTS[name] = stamp
    return stamp

class LabProxy:
    def __init__(self):
        self.cut = False
        self.sockets = set()

    def disconnect(self):
        self.cut = True
        for writer in list(self.sockets):
            writer.close()

    async def accept(self, client_r, client_w):
        backend_w = None
        self.sockets.add(client_w)
        async def pump(reader, writer):
            while data := await reader.read(65536):
                writer.write(data)
                await writer.drain()
        try:
            if self.cut:
                # Simulate blackhole for this proxy's own gRPC connections.
                # Drain without sending any application data across the link.
                while await client_r.read(65536):
                    pass
                return
            backend_r, backend_w = await asyncio.open_connection("127.0.0.1", 50051)
            self.sockets.add(backend_w)
            if self.cut:
                return
            tasks = [asyncio.create_task(pump(client_r, backend_w)),
                     asyncio.create_task(pump(backend_r, client_w))]
            _, pending = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            for t in pending:
                t.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
        except (ConnectionError, OSError):
            pass
        finally:
            for w in (backend_w, client_w):
                if w is not None:
                    w.close()
                    self.sockets.discard(w)

def events(path):
    rows = []
    for m in re.finditer(r"\[PERF\] component=worker event=(sample_prepare|send_queue|rpc_total) event_time_ms=(\d+) trace_id=\S*:(\d+)([^\r\n]*)", path.read_text(errors="replace")):
        name, ts, seq, fields = m.groups()
        pairs = dict(re.findall(r" (\w+)=([^\s]+)", fields))
        rows.append(dict(event=name, utc_ms=int(ts), seq=int(seq), state=pairs.get("state", ""),
                         result=pairs.get("result", ""), queue_depth=pairs.get("queue_depth", ""),
                         retries=pairs.get("retry_count", ""), queue_priority=pairs.get("queue_priority", ""),
                         queue_dropped_total=pairs.get("queue_dropped_total", "")))
    return rows

def summarize(rows):
    cut, restored = (EVENTS.get(key) for key in ("link_cut", "link_restored"))
    if cut is None or restored is None:
        return {"evaluated": False}
    after = [r["utc_ms"] for r in rows if r["event"] == "rpc_total" and
             r["result"] == "success" and r["utc_ms"] >= restored]
    forbidden = [r["utc_ms"] for r in rows if r["event"] == "rpc_total" and
                 r["result"] == "success" and cut + 1000 <= r["utc_ms"] < restored]
    cohort = {r["seq"]: r for r in rows if r["event"] == "sample_prepare" and cut <= r["utc_ms"] < restored}
    popped = {r["seq"] for r in rows if r["event"] == "send_queue"}
    finals = {r["seq"]: r["result"] for r in rows if r["event"] == "rpc_total"}
    results = collections.Counter()
    by_state = collections.defaultdict(collections.Counter)
    by_priority = collections.defaultdict(collections.Counter)
    cutoff = EVENTS.get("worker_before_stop", 0)
    # Only label missing enqueued items as evicted after newer samples are
    # confirmed sent after restoration. An undrained tail is not a loss.
    drained_past = max((r["seq"] for r in rows if r["event"] == "rpc_total" and
                       r["result"] == "success" and restored < r["utc_ms"] < cutoff), default=-1)
    for seq, r in cohort.items():
        if r["result"] == "queue_rejected":
            kind = "queue_rejected"
        elif seq in finals:
            kind = "rpc_" + finals[seq]
        elif seq < drained_past and seq not in popped:
            kind = "queue_evicted"
        else:
            kind = "unclassified"
        results[kind] += 1
        by_state[r["state"]][kind] += 1
        by_priority[{"0":"ordinary","1":"diagnostic"}.get(r["queue_priority"],"unknown")][kind] += 1
    return {"evaluated": True, "duration_ms": restored-cut,
            "recovery_ms": min(after)-restored if after else None,
            "first_success_excludes_inflight_first_second": True,
            "successes_during_cut_after_grace": len(forbidden),
            "cut_sample_count": len(cohort), "cut_sample_outcomes": dict(results),
            "cut_sample_outcomes_by_state": {k: dict(v) for k,v in by_state.items()},
            "cut_sample_outcomes_by_queue_priority": {k: dict(v) for k,v in by_priority.items()},
            "all_samples_final_queue_dropped_total": max((int(r["queue_dropped_total"]) for r in rows if r["queue_dropped_total"].isdigit()), default=None),
            "max_observed_queue_depth_after_pop": max((int(r["queue_depth"]) for r in rows if r["queue_depth"].isdigit()), default=0)}

def get_http(path):
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with opener.open("http://127.0.0.1:3000" + path, timeout=3) as response:
        return json.load(response)

async def run_command(args, timeout=45):
    p = await asyncio.create_subprocess_exec(*args, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE)
    try:
        stdout, stderr = await asyncio.wait_for(p.communicate(), timeout)
    except asyncio.TimeoutError:
        p.kill()
        await p.wait()
        raise
    if p.returncode:
        raise RuntimeError(f"{args[0]} failed ({p.returncode})")
    return stdout.decode().strip()

async def port(port_num):
    for _ in range(30):
        try:
            _, w = await asyncio.open_connection("127.0.0.1", port_num)
            w.close()
            return
        except OSError:
            await asyncio.sleep(.5)
    raise RuntimeError(f"local port {port_num} not ready")

def cpu_causes(item):
    return any(
        any("CPU_SATURATION" in str(x) for x in rc.values())
        for rc in item.get("root_causes", []) if isinstance(rc, dict)
    )

def incident_meta(i):
    return {k: i.get(k) for k in ("id", "severity", "state", "active", "start_time_ms",
                                  "end_time_ms", "evidence_count")} | {"cpu_saturation": cpu_causes(i)}

async def main():
    OUT.mkdir(exist_ok=False)
    worker_path, manager_path = TMP / "recovery-worker.log", TMP / "recovery-manager.log"
    log_streams = []
    pids = []
    outcome = {"mysql": {"evaluated": False}, "trace": "relative job data; identifiers omitted"}
    error = None
    async def launch(args, log, env=None):
        f = log.open("wb")
        log_streams.append(f)
        p = await asyncio.create_subprocess_exec(*args, env=env, stdout=f, stderr=f)
        pids.append(p)
        return p

    try:
        env = os.environ | {"MONITOR_MYSQL_HOST": "127.0.0.1", "MONITOR_MYSQL_USER": "benchmark",
                            "MONITOR_MYSQL_PASSWORD": "benchmark_only_password",
                            "MONITOR_MYSQL_DATABASE": "monitor_db", "MONITOR_VERBOSE_METRICS": "0",
                            "KERNSCOPE_DIAGNOSTIC_LOG":"1"}
        await launch(["./build-hosted/manager/manager", "127.0.0.1:50051"], manager_path, env)
        await port(50051)
        bff_env = {k: v for k, v in os.environ.items() if not k.startswith("DEEPSEEK")}
        bff_env.update(HOST="127.0.0.1", MANAGER_ADDRESS="127.0.0.1:50051")
        await launch(["node", "web_dashboard_example/server.js"], TMP / "recovery-bff.log", bff_env)
        await port(3000)

        proxy = LabProxy()
        server = await asyncio.start_server(proxy.accept, "127.0.0.1", 55051)
        async with server:
            await launch(["sudo", "-n", "env", "MONITOR_PERF_TRACE=1", "KERNSCOPE_DIAGNOSTIC_LOG=1",
                          "KERNSCOPE_NORMAL_INTERVAL_MS=1000", "KERNSCOPE_SUSPECT_INTERVAL_MS=1000",
                          "KERNSCOPE_DIAGNOSTIC_INTERVAL_MS=1000", "KERNSCOPE_COOLDOWN_SEC=8",
                          "KERNSCOPE_BENCH_SENDER_MAX_QUEUE_ITEMS=8",
                          "timeout", "200", "./build-hosted/worker/worker", "127.0.0.1:55051", "1"],
                         worker_path)
            mark("worker_start")
            await asyncio.sleep(14)
            if not any(r["event"] == "rpc_total" and r["result"] == "success" for r in events(worker_path)):
                raise RuntimeError("no healthy Worker RPC before link fault; Worker running=" + str(pids[-1].returncode is None))
            baseline = await asyncio.to_thread(get_http, "/api/incidents")
            baseline_ids = {i["id"] for i in baseline.get("incidents", [])}
            proxy.disconnect()
            mark("link_cut")
            await asyncio.sleep(14)
            await launch(["stress-ng", "--cpu", str(min(4, os.cpu_count() or 1)),
                          "--timeout", "65s", "--metrics-brief"], TMP / "recovery-stress.log")
            mark("cpu_start")
            await asyncio.sleep(16)
            # Disconnect blackholed connections too, forcing the next channel onto the restored path.
            proxy.disconnect()
            proxy.cut = False
            mark("link_restored")

            incident = None
            for _ in range(12):
                await asyncio.sleep(2)
                try:
                    listing = await asyncio.to_thread(get_http, "/api/incidents")
                    candidates = [i for i in listing.get("incidents", [])
                                  if i["id"] not in baseline_ids and i.get("active") and cpu_causes(i)]
                    if candidates:
                        incident = candidates[0]
                        break
                except OSError:
                    pass
            if incident is None:
                outcome["mysql"]["reason"] = "no new active CPU_SATURATION incident persisted before DB stop"
            else:
                ident = str(incident["id"])
                path = "/api/incidents/" + ident
                pre_detail = (await asyncio.to_thread(get_http, path))["incident"]
                outcome["mysql"]["before"] = incident_meta(incident)
                outcome["mysql"]["before_evidence_count"] = len(pre_detail.get("evidence", []))
                await run_command(COMPOSE + ["stop", "-t", "3", "mysql"])
                mark("db_stopped")
                await run_command(COMPOSE + ["ps", "--status", "exited", "-q", "mysql"])
                state = await run_command(COMPOSE + ["ps", "--status", "running", "-q", "mysql"])
                outcome["mysql"]["container_not_running"] = not state
                for _ in range(15):
                    await asyncio.sleep(1)
                    text = manager_path.read_text(errors="replace")
                    found_degraded = f"diagnostic persistence degraded; incident {ident} remains available in memory" in text
                    if not found_degraded:
                        continue
                    try:
                        final_list = await asyncio.to_thread(get_http, "/api/incidents")
                        final_detail = (await asyncio.to_thread(get_http, path))["incident"]
                        final_inc = next((i for i in final_list.get("incidents", []) if str(i["id"]) == ident), None)
                        if final_inc and str(final_detail["id"]) == ident:
                            outcome["mysql"].update(evaluated=True, after=incident_meta(final_inc),
                                mode="in-memory IncidentStore", degraded_log_matched=True,
                                after_evidence_count=len(final_detail.get("evidence", [])))
                            mark("fallback_confirmed")
                            break
                    except (OSError, KeyError):
                        pass
                if not outcome["mysql"]["evaluated"]:
                    outcome["mysql"]["reason"] = "missing matched degrade log or successful list/detail read while DB stopped"
            await asyncio.sleep(4)
    except (RuntimeError, OSError, asyncio.TimeoutError, KeyError) as exc:
        error = type(exc).__name__ + ": " + str(exc)
    finally:
        mark("worker_before_stop")
        for p in reversed(pids):
            if p.returncode is None:
                p.terminate()
        for p in reversed(pids):
            try:
                await asyncio.wait_for(p.wait(), 6)
            except asyncio.TimeoutError:
                p.kill()
                await p.wait()
        for f in log_streams:
            f.close()
        rows = events(worker_path) if worker_path.exists() else []
        outcome.update(events_utc_ms=EVENTS, link=summarize(rows), error=error,
                       topology="same hosted VM; Worker-only loopback TCP proxy; not a full machine/network outage",
                       worker_intervals_ms=1000, configured_queue_limit_items=8,
                       commands={"link": "close existing proxy flows, blackhole new flows for 30 s",
                                 "cpu": "stress-ng --cpu min(4,nproc) --timeout 65s",
                                 "db": "docker compose -p kernscope-recovery stop -t 3 mysql"})
        (OUT/"summary.json").write_text(json.dumps(outcome, indent=2) + "\n")
        with (OUT/"worker_trace.csv").open("w") as output:
            fieldnames = ["event", "utc_ms", "seq", "state", "result", "queue_depth", "retries", "queue_priority", "queue_dropped_total"]
            w = csv.DictWriter(output, fieldnames)
            w.writeheader()
            w.writerows(rows)
        print(json.dumps(outcome, indent=2))
        if error or outcome["link"].get("recovery_ms") is None or outcome["link"].get("successes_during_cut_after_grace"):
            return 1
        return 0

if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
