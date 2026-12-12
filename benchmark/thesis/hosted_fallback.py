"""Test read-only incident queries after stopping this job's own MySQL."""
import asyncio
import json
import os
import re
import time
import urllib.error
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

    result = {"grpc": {}, "http": {}, "before": None, "during": None, "evaluated": False,
              "runtime": "single GitHub Ubuntu runner; real Worker and own ephemeral MySQL only"}
    try:
        env = os.environ | {"MONITOR_MYSQL_HOST": "127.0.0.1", "MONITOR_MYSQL_USER": "benchmark",
                            "MONITOR_MYSQL_PASSWORD": "benchmark_only_password",
                            "MONITOR_MYSQL_DATABASE": "monitor_db", "KERNSCOPE_DIAGNOSTIC_LOG": "1",
                            "KERNSCOPE_MYSQL_CONNECT_TIMEOUT_SEC": "2", "KERNSCOPE_MYSQL_READ_TIMEOUT_SEC": "2"}
        manager = await launch(["./build-hosted/manager/manager", "127.0.0.1:50051"], "manager", env)
        await port(50051)
        bff_env = {k: v for k, v in os.environ.items() if not k.startswith("DEEPSEEK")}
        bff_env.update(HOST="127.0.0.1", MANAGER_ADDRESS="127.0.0.1:50051",
                       XDG_CONFIG_HOME=str(TMP / "fallback-clean-config"))
        await launch(["node", "web_dashboard_example/server.js"], "bff", bff_env)
        await port(3000)
        async def mysql(query):
            return await run_command(COMPOSE + ["exec","-T","-e","MYSQL_PWD=benchmark_only_password",
                "mysql","mysql","-ubenchmark","-N","monitor_db","-e",query])
        result["mysql_version"] = await mysql("SELECT VERSION()")
        await mysql("ALTER TABLE diagnostic_incident AUTO_INCREMENT = 5001")
        node = await asyncio.create_subprocess_exec("node","benchmark/thesis/mysql_outage_rpc.js",
            stdin=asyncio.subprocess.PIPE,stdout=asyncio.subprocess.PIPE)
        pids.append(node)
        async def rpc(name, args=None):
            node.stdin.write((json.dumps({"name":name,"payload":args or {}})+"\n").encode())
            await node.stdin.drain()
            return json.loads(await asyncio.wait_for(node.stdout.readline(), 6))
        async def bff(path):
            try:
                reply = await asyncio.to_thread(get_http, path)
                detail = reply.get("incident") or {}
                return {"status":200,"id":str(detail.get("id","")),
                        "evidence_count":len(detail.get("evidence",[]))}
            except urllib.error.HTTPError as exc:
                return {"status":exc.code,"body":{"classification":"incident query failed"}}
            except OSError:
                return {"status":0,"body":{"classification":"timeout or connection error"}}
        result["grpc"]["healthy_empty"] = await rpc("GetIncidents", {"server_name":"fixture-no-match"})
        result["grpc"]["healthy_missing"] = await rpc("GetIncidentDetail", {"incident_id":"1"})
        empty = result["grpc"]["healthy_empty"]
        assert empty["code"] == 0 and empty["source"] == "mysql" and empty["total_count"] == 0
        assert result["grpc"]["healthy_missing"]["code"] == 5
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
                raw = await rpc("GetIncidents")
                last_list = raw.get("incidents", [])
                before = next((i for i in last_list if str(i["id"]) not in previous and
                             i.get("evidence_count", 0) > 0 and int(i["id"]) >= 5001), None)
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
        args = {"incident_id": iid}
        result["grpc"]["before_detail"] = await rpc("GetIncidentDetail", args)
        result["http"]["before_detail"] = await bff(path)
        mark("incident_seen_in_sql_backed_list")
        mark("db_kill_command_started")
        await run_command(["docker", "kill", "--signal", "KILL", owned_db_id])
        mark("db_stopped")
        result["mysql_container_not_running"] = not await run_command(COMPOSE + ["ps", "--status", "running", "-q", "mysql"])
        result["grpc"]["outage_detail"] = await rpc("GetIncidentDetail",args)
        result["grpc"]["outage_list"] = await rpc("GetIncidents")
        result["grpc"]["outage_active"] = await rpc("GetActiveDiagnosis")
        result["grpc"]["outage_local_collision"] = await rpc("GetIncidentDetail",{"incident_id":"1"})
        result["http"]["outage_detail"] = await bff(path)
        result["manager_alive_during_outage"] = manager.returncode is None
        await run_command(COMPOSE+["up","-d","--wait","--wait-timeout","100","mysql"],110)
        mark("db_restarted")
        after = {}
        for _ in range(25):
            await asyncio.sleep(1)
            after = await rpc("GetIncidentDetail",args)
            if after.get("source") == "mysql" and after.get("code") == 0:
                break
        result["grpc"]["recovered_detail"] = after
        result["http"]["recovered_detail"] = await bff(path)
        result["rows_after_restart"] = int(await mysql("SELECT COUNT(*) FROM server_performance"))
        calls = result["grpc"]
        expected_start = str(before["start_time_ms"])
        def correct(phase,source):
            item = calls[phase]
            return item.get("code") == 0 and item.get("source") == source and item.get("incident",{}).get("id") == iid and item["incident"].get("start_time_ms") == expected_start
        result["evaluated"] = correct("before_detail","mysql") and correct("outage_detail","memory") and correct("recovered_detail","mysql") and all(v["status"] == 200 and v["id"] == iid for v in result["http"].values()) and calls["outage_local_collision"].get("code") == 5 and calls["outage_active"].get("code") == 0 and calls["outage_active"].get("source") == "memory" and calls["outage_list"].get("source") == "memory" and iid in [x["id"] for x in calls["outage_list"].get("incidents",[])]
        return 0 if result["evaluated"] else 1
    except (RuntimeError, ValueError, OSError, asyncio.TimeoutError, KeyError, AssertionError) as e:
        import traceback
        result["error"] = type(e).__name__ + ": " + str(e)
        result["error_line"] = traceback.extract_tb(e.__traceback__)[-1].lineno
        result["manager_exit"] = manager.returncode if "manager" in locals() else None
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
            allow = ("Starting Monitor", "Listening on:", "Monitor Client listening", "QueryManager:", "Failed to initialize Manager", "DiagnosticPersistence:", "ERROR: diagnostic persistence degraded", "mysql_real_connect failed:")
            result["manager_milestones"] = [re.sub(r"mysql_real_connect failed:.*$", "mysql_real_connect failed [redacted]", l) for l in lines if l.startswith(allow)][-25:]
            result["manager_diag_evidence_observations"] = [l for l in lines if l.startswith("[KernScopeManager]")][-30:]
        raw = json.dumps(result, indent=2) + "\n"
        (OUT / "fallback-summary.json").write_text(raw)
        print(raw)

if __name__ == "__main__":
    raise SystemExit(asyncio.run(trial()))
