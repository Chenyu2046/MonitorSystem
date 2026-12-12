"""Test read-only incident queries after stopping this job's own MySQL."""
import asyncio
import json
import os
import re
import time
from pathlib import Path

from hosted_recovery import (OUT, TMP, COMPOSE, get_http, incident_meta, port, run_command, mark, EVENTS)

async def trial():
    OUT.mkdir(exist_ok=False)
    pids = []
    streams = []
    async def launch(args, name, extra=None):
        f = (TMP / f"fallback-{name}.log").open("wb")
        streams.append(f)
        p = await asyncio.create_subprocess_exec(*args, stdout=f, stderr=f, env=extra)
        pids.append(p)
        return p

    result = {"before": None, "during": None, "evaluated": False,
              "runtime": "single GitHub Ubuntu runner; real Worker and own ephemeral MySQL only"}
    try:
        env = os.environ | {"MONITOR_MYSQL_HOST": "127.0.0.1", "MONITOR_MYSQL_USER": "benchmark",
                            "MONITOR_MYSQL_PASSWORD": "benchmark_only_password",
                            "MONITOR_MYSQL_DATABASE": "monitor_db", "KERNSCOPE_DIAGNOSTIC_LOG": "1"}
        manager = await launch(["./build-hosted/manager/manager", "127.0.0.1:50051"], "manager", env)
        await port(50051)
        bff_env = {k: v for k, v in os.environ.items() if not k.startswith("DEEPSEEK")}
        bff_env.update(HOST="127.0.0.1", MANAGER_ADDRESS="127.0.0.1:50051",
                       XDG_CONFIG_HOME=str(TMP / "fallback-clean-config"))
        await launch(["node", "web_dashboard_example/server.js"], "bff", bff_env)
        await port(3000)
        await launch(["sudo", "-n", "env", "KERNSCOPE_DIAGNOSTIC_LOG=1",
                      "KERNSCOPE_NORMAL_INTERVAL_MS=1000", "KERNSCOPE_SUSPECT_INTERVAL_MS=1000",
                      "KERNSCOPE_DIAGNOSTIC_INTERVAL_MS=1000", "KERNSCOPE_COOLDOWN_SEC=8",
                      "timeout", "200", "./build-hosted/worker/worker", "127.0.0.1:50051", "1"],
                     "worker")
        mark("worker_started")
        await asyncio.sleep(55)
        initial_count = await run_command(COMPOSE + ["exec","-T","-e","MYSQL_PWD=benchmark_only_password",
                       "mysql","mysql","-ubenchmark","-N","monitor_db","-e",
                       "SELECT COUNT(*) FROM server_performance;"])
        result["warmup_mysql_performance_rows"] = int(initial_count)
        if result["warmup_mysql_performance_rows"] < 3:
            raise RuntimeError("Worker had not persisted real telemetry before CPU test")
        initial = await asyncio.to_thread(get_http, "/api/incidents")
        previous = {str(i["id"]) for i in initial.get("incidents", [])}
        owned_db_id = await run_command(COMPOSE + ["ps", "--status", "running", "-q", "mysql"])
        if not re.fullmatch(r"[a-f0-9]{12,64}", owned_db_id):
            raise RuntimeError("expected exactly one isolated MySQL instance")
        await launch(["stress-ng", "--cpu", str(min(4, os.cpu_count() or 1)),
                      "--timeout", "90s", "--metrics-brief"], "stress")
        mark("cpu_load_started")
        before = None
        last_list = []
        until = time.monotonic() + 70
        while time.monotonic() < until:
            await asyncio.sleep(.15)
            try:
                raw = await asyncio.to_thread(get_http, "/api/incidents")
                last_list = raw.get("incidents", [])
                before = next((i for i in last_list if str(i["id"]) not in previous and
                             i.get("active") and i.get("evidence_count", 0) > 0), None)
                if before:
                    break
            except OSError:
                pass
        result["incident_candidates_from_real_worker"] = [incident_meta(i) for i in last_list]
        if not before:
            result["reason"]="No new active real incident with evidence; database not stopped."
            return 1
        iid = str(before["id"])
        path = "/api/incidents/" + iid
        result["before"] = incident_meta(before)
        mark("active_incident_seen_in_sql_backed_list")
        mark("db_kill_command_started")
        await run_command(["docker", "kill", "--signal", "KILL", owned_db_id])
        mark("db_stopped")
        result["mysql_container_not_running"] = not await run_command(COMPOSE + ["ps", "--status", "running", "-q", "mysql"])
        result["query_errors_during_outage"] = []
        for _ in range(22):
            await asyncio.sleep(1)
            try:
                after_list = await asyncio.to_thread(get_http, "/api/incidents")
                after_detail = (await asyncio.to_thread(get_http, path))["incident"]
                after = next((i for i in after_list.get("incidents", []) if str(i["id"]) == iid), None)
                if not after or str(after_detail["id"]) != iid:
                    continue
                m = (TMP / "fallback-manager.log").read_text(errors="replace")
                degraded_ids = re.findall(r"diagnostic persistence degraded; incident (\d+) remains available in memory", m)
                if iid not in degraded_ids:
                    continue
                result["incident_ids_with_write_degraded"] = sorted(set(degraded_ids))
                result["fallback_trigger"] = "confirmed persisted-incident write degradation"
                result["during"] = incident_meta(after) | {"detail_evidence_count": len(after_detail.get("evidence", []))}
                result["matched_degraded_log"] = True
                result["evaluated"] = bool(result["mysql_container_not_running"] and after_detail.get("evidence"))
                mark("fallback_confirmed")
                break
            except (OSError, KeyError) as exc:
                result["query_errors_during_outage"].append(type(exc).__name__ + ":" + str(getattr(exc, "code", "")))
        result["manager_alive_during_outage"] = manager.returncode is None
        if not result["evaluated"]:
            result["reason"] = "No matched degradation and same-ID list/detail evidence while database was stopped."
        return 0 if result["evaluated"] else 1
    except (RuntimeError, ValueError, OSError, asyncio.TimeoutError, KeyError) as e:
        result["error"] = type(e).__name__ + ": " + str(e)
        return 1
    finally:
        for p in reversed(pids):
            if p.returncode is None:
                try:
                    p.terminate()
                except ProcessLookupError:
                    pass
        for p in reversed(pids):
            try:
                await asyncio.wait_for(p.wait(), 5)
            except asyncio.TimeoutError:
                p.kill()
                await p.wait()
        for f in streams:
            f.close()
        result["events_utc_ms"] = EVENTS
        m = TMP / "fallback-manager.log"
        if m.exists():
            lines = m.read_text(errors="replace").splitlines()
            result["manager_diag_evidence_observations"] = [l for l in lines if l.startswith("[KernScopeManager]")][-30:]
        raw = json.dumps(result, indent=2) + "\n"
        (OUT / "fallback-summary.json").write_text(raw)
        print(raw)

if __name__ == "__main__":
    raise SystemExit(asyncio.run(trial()))
