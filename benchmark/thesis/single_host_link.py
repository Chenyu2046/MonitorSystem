#!/usr/bin/env python3
"""CI-only benchmark on one isolated VM. Test traffic cannot leave its veth."""
import argparse
import collections
import csv
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import re
import shlex
import socket
import statistics
import subprocess as sp
import threading
import time

manager = Path("build-link/manager/manager").resolve()
worker = Path("build-link/worker/worker").resolve()
loadgen = Path("build-link/benchmark/push_benchmark").resolve()

def utc():
    return datetime.now(timezone.utc).isoformat()

def emit_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n")

def privileged_client(args, *command):
    return ["sudo", "-n", "ip", "netns", "exec", args.ns, *map(str, command)]

def client(args, *command):
    return privileged_client(
        args, "setpriv", "--reuid=" + os.environ["LINK_UID"],
        "--regid=" + os.environ["LINK_GID"], "--clear-groups", *command)

def stop(p):
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(8)
        except sp.TimeoutExpired:
            p.kill()
            p.wait(3)
    return p.returncode

def run_iperf(a):
    extra = ["-R"] if a.direction == "reverse" else []
    server_cmd = ["iperf3", "-s", "-1", "-B", a.server, "--idle-timeout", "8"]
    command = client(a, "iperf3", "-c", a.server, "-B", a.client, "-t", "4", "-P", "1", "-J", *extra)
    meta = {"direction": a.direction, "started_utc": utc(),
            "server": shlex.join(server_cmd), "client": shlex.join(command)}
    with (a.out / (a.id + ".server.log")).open("w") as log:
        process = sp.Popen(server_cmd, stdout=log, stderr=sp.STDOUT)
        try:
            time.sleep(.25)
            r = sp.run(command, capture_output=True, text=True, timeout=15)
            raw = r.stdout.replace(socket.gethostname(), "[RUNNER]")
            (a.out / (a.id + ".iperf.json")).write_text(raw)
            (a.out / (a.id + ".client.stderr")).write_text(r.stderr)
            j = json.loads(raw)
            meta["status"] = r.returncode
            meta["receiver_gbps"] = (j.get("end", {}).get("sum_received", {}).get("bits_per_second", 0) / 1e9)
            print("veth iperf receive", a.id, meta["receiver_gbps"], "Gb/s", flush=True)
            if r.returncode or not meta["receiver_gbps"]:
                raise RuntimeError(j.get("error") or r.stderr or "empty result")
        finally:
            stop(process)
            meta["ended_utc"] = utc()
            emit_json(a.out / (a.id + ".metadata.json"), meta)

def query(a, query):
    cmd = ["docker", "exec", "-e", "MYSQL_PWD=benchmark_only_password", a.container,
           "mysql", "-ubenchmark", "-N", "monitor_db", "-e", query]
    return sp.check_output(cmd, text=True, timeout=6).strip()

def count(a, prefix=None):
    sql = "SELECT COUNT(*) FROM server_performance"
    if prefix:
        assert re.fullmatch(r"[a-z0-9-]+", prefix)
        sql += " WHERE server_name LIKE '" + prefix + "-worker-%'"
    return int(query(a, sql))

def sample(path, tasks, done):
    p = {}
    units = os.sysconf("SC_CLK_TCK")
    page = os.sysconf("SC_PAGE_SIZE")
    with path.open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["utc", "process", "cpu_pct_one_core", "rss_mib"])
        while not done.is_set():
            now = time.monotonic()
            for name, pid in tasks.items():
                try:
                    s = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
                    ticks = int(s[11])+int(s[12])
                    rss = int(s[21])*page/1048576
                except (OSError, ValueError, IndexError):
                    continue
                cpu = 100*(ticks-p[name][0])/units/(now-p[name][1]) if name in p else ""
                writer.writerow([utc(),name,cpu,rss])
                p[name] = (ticks,now)
            f.flush()
            done.wait(1)

def start_manager(a, bind, log):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("KERNSCOPE_", "MONITOR_"))}
    env.update(MONITOR_MYSQL_HOST="127.0.0.1", MONITOR_MYSQL_USER="benchmark",
               MONITOR_MYSQL_PASSWORD="benchmark_only_password", MONITOR_MYSQL_DATABASE="monitor_db",
               MONITOR_VERBOSE_METRICS="0")
    cmd = [str(manager), bind + ":50051"]
    with log.open("w") as f:
        f.write("$ " + shlex.join(cmd) + "\n"); f.flush()
        p=sp.Popen(cmd, stdout=f, stderr=sp.STDOUT, env=env)
    # Verify the service from the actual caller side. This handles IPv4-mapped
    # listeners and tests the firewall/namespace path, not just a log string.
    probe = ["python3", "-c", "import socket,sys; socket.create_connection((sys.argv[1], 50051), .3).close()", bind]
    if bind != "127.0.0.1":
        probe = client(a, *probe)
    for _ in range(30):
        if p.poll() is not None:
            raise RuntimeError(log.read_text()[-2000:])
        result = sp.run(probe, stdout=sp.DEVNULL, stderr=sp.PIPE, text=True, timeout=2)
        if result.returncode == 0:
            return p
        time.sleep(.2)
    stop(p)
    raise RuntimeError("Manager failed functional loopback/veth readiness for " + bind +
                       ": " + result.stderr[-400:] + "\n" + log.read_text()[-1000:])

def rank_ms(values, q):
    return sorted(values)[max(0, math.ceil(len(values)*q)-1)]/1000 if values else None

def one(a, tag, link, nodes, seconds, interval, burst):
    path = a.out / tag
    path.mkdir()
    bind = a.server if link == "veth" else "127.0.0.1"
    args = [str(loadgen),"--target",bind+":50051", "--workers",str(nodes),"--duration-seconds",str(seconds),
            "--interval-ms",str(interval),"--run-id",tag,"--output",str(path/"rpc.csv")]
    if not burst:
        args.append("--stagger-start")
    cmd = client(a,*args) if link=="veth" else args
    r = {"trial":tag,"link":link,"started_utc":utc(),"loadgen":shlex.join(cmd),
         "synthetic_workers":nodes,"nominal_seconds":seconds,"interval_ms":interval,
         "arrival":"burst" if burst else "staggered",
         "nominal_offered_rps":nodes*1000/interval,
         "planned_samples":nodes*math.ceil(seconds*1000/interval)}
    r["loadgen"] = r["loadgen"].replace(str(Path.cwd()) + "/", "REPO/")
    emit_json(path/"config.json",r)
    m = start_manager(a, bind, path/"manager.log")
    done = threading.Event()
    thread = None
    try:
        start = time.monotonic()
        with (path/"client.log").open("w") as log:
            p = sp.Popen(cmd, stdout=log, stderr=sp.STDOUT)
            thread = threading.Thread(target=sample,
                args=(path/"resources.csv",{"manager":m.pid,"mysql":a.db_pid,"client_launcher":p.pid},done))
            thread.start()
            try:
                r["client_rc"] = p.wait(60)
            except sp.TimeoutExpired:
                r["censored"] = "60 s load-generator wall timeout"
                if link == "veth":
                    # The isolated namespace owns only test processes; do not touch host services.
                    for pid in sp.check_output(["sudo","-n","ip","netns","pids",a.ns],text=True).split():
                        sp.run(["sudo","-n","kill","-TERM",pid],check=False)
                r["client_rc"] = stop(p)
        r["client_wall_s"] = round(time.monotonic()-start,5)
        done.set();thread.join(2)
        if (path/"rpc.csv").is_file():
            raw = list(csv.DictReader((path/"rpc.csv").open()))
            good = [int(row["latency_us"]) for row in raw if int(row["success"])]
            c = collections.Counter(int(row["status_code"]) for row in raw)
            r.update(sent=len(raw),accepted_rpc=len(good),status_8=c[8],status_codes=dict(c),
                     p50_ms=rank_ms(good,.50),p95_ms=rank_ms(good,.95),p99_ms=rank_ms(good,.99),
                     attempted_rps=round(len(raw)/r["client_wall_s"],3),
                     accepted_rps=round(len(good)/r["client_wall_s"],3))
        else:
            r["censored"] = r.get("censored",f"client exited {r['client_rc']} without RPC CSV")
        with (path/"persistence-polls.csv").open("w",newline="") as f:
            wr=csv.writer(f);wr.writerow(["utc","elapsed_s","persisted"])
            for _ in range(21 if "accepted_rpc" in r else 1):
                db=count(a,tag);elapsed=round(time.monotonic()-start,5)
                wr.writerow([utc(),elapsed,db]);f.flush()
                if db>=r.get("accepted_rpc",0):
                    if "accepted_rpc" in r: r["all_accepted_first_observed_s"] = elapsed
                    break
                time.sleep(1)
    finally:
        done.set()
        if thread is not None: thread.join(2)
        r["manager_rc"] = stop(m)
        r["ended_utc"] = utc()
        persist=count(a,tag)
        r["persisted"] = persist
        r["persisted_per_wall_s"] = round(persist/max(time.monotonic()-start,.001),3)
        stats = re.findall(r"processing_stats (.*)", (path/"manager.log").read_text())
        if stats:
            r.update({"manager_"+k:int(v) for k,v in re.findall(r"(\w+)=([0-9]+)",stats[-1])})
        if (path/"resources.csv").is_file():
            rr=list(csv.DictReader((path/"resources.csv").open()))
            for component in ("manager","mysql","client_launcher"):
                for key in ("cpu_pct_one_core","rss_mib"):
                    vals=[float(q[key]) for q in rr if q["process"]==component and q[key]]
                    if vals:
                        r[component+"_avg_"+key] = round(statistics.fmean(vals),3)
                        r[component+"_peak_"+key] = round(max(vals),3)
        r["reconciled"] = ("sent" in r and r["sent"]==r["planned_samples"]
            and r["accepted_rpc"]==r.get("manager_accepted")==r.get("manager_processed")==persist
            and r["status_8"]==r.get("manager_queue_full")
            and r.get("manager_persistence_failed")==r.get("manager_persistence_rejected")==0
            and r["sent"]==r["accepted_rpc"]+r["status_8"] and r["manager_rc"]==0)
        emit_json(path/"summary.json",r)
        print(json.dumps(r), flush=True)
    return r

def real_worker(a):
    if a.devices != "ready":
        return {"status":"blocked", "reason":"matching kernel devices unavailable"}
    log=a.out/"real-worker-manager.log"
    bind=a.server
    before=count(a)
    proc=start_manager(a,bind,log)
    try:
        with (a.out/"real-worker.log").open("w") as f:
            command=privileged_client(a,"timeout","--signal=TERM","--kill-after=2","10",worker,bind+":50051","1")
            f.write("$ " + shlex.join(command).replace(str(Path.cwd())+"/","REPO/")+"\n")
            f.flush()
            p=sp.run(command,stdout=f,stderr=sp.STDOUT,timeout=15)
        after=count(a)
        emit_json(a.out/"real-worker-proof.json",{"before_rows":before,"after_rows":after,
          "device_status":a.devices,"worker_rc":p.returncode,"ended_utc":utc()})
        return {"status":"passed" if after-before>=3 else "failed",
                "new_real_worker_rows":after-before, "target":bind+":50051",
                "path":"client network namespace to host veth"}
    finally:
        stop(proc)

def refinement(a):
    path=a.out/"boundary-summary.json"
    data={"description":"one-VM veth, default Manager queues; 200 synchronized clients, 9-second slots, two repetitions per interval",
          "start_utc":utc(),"rates":[400,500,600,700,800],"rows":[]}
    emit_json(path,data)
    try:
        order=[500,400,333,286,250]
        for rep, intervals in enumerate((order,order[::-1]),1):
            for interval in intervals:
                try:
                    row=one(a,f"boundary-veth-{interval}-{rep}","veth",200,9,interval,True)
                except (RuntimeError, sp.SubprocessError, OSError) as e:
                    data["aborted"]={"interval_ms":interval,"repeat":rep,"reason":str(e)}
                    raise
                data["rows"].append(row)
                emit_json(path,data)
                if not row["reconciled"]:
                    data["aborted"]={"interval_ms":interval,"repeat":rep,"reason":"unreconciled or censored; do not extend load"}
                    raise RuntimeError(data["aborted"]["reason"])
    finally:
        data["end_utc"]=utc()
        emit_json(path,data)

def main_runs(a):
    results={"topology":"one VM; client inside veth netns, Manager and MySQL on host", "start_utc":utc(),
             "methodology":"Bounded finite local test. C++ benchmark has one synchronous RPC per virtual worker and catches up outstanding slots; offered rate nominal, actual and censored separate. CPU%=one core. Default queue, warm reused DB, sequential fresh Manager. Veth not VPC/physical link.", "matched":[], "saturation":[]}
    result_path=a.out/"summary.json"
    try:
        try:
            results["real_worker"]=real_worker(a)
        except (RuntimeError, OSError, sp.SubprocessError) as e:
            results["real_worker"]={"status":"failed","reason":str(e)}
        emit_json(result_path,results)
        for rep,order in enumerate([("loopback","veth"),("veth","loopback"),("loopback","veth")],1):
            for link in order:
                row=one(a,f"matched-{link}-{rep}",link,100,15,1000,False)
                results["matched"].append(row)
                emit_json(result_path,results)
        previous=None
        rate_limits=(500,250,125,60,30)
        for inter in rate_limits:
            row=one(a,f"ramp-veth-{inter}-1","veth",200,9,inter,True)
            results["saturation"].append(row)
            emit_json(result_path,results)
            nominal=row["nominal_offered_rps"]
            if (not row["reconciled"] or row.get("status_8",0)>max(10,.02*row.get("sent",0))
                or (row.get("attempted_rps",0)<.80*nominal)
                or (row.get("all_accepted_first_observed_s",100)-row.get("client_wall_s",0)>5)):
                results["trigger_interval_ms"]=inter
                results["trigger"]="first observed >2% RESOURCE_EXHAUSTED, <80% nominal achieved attempts, >5s persistence drain, unreconciled or censored"
                # A timed-out sample remains evidence but is not rerun to exhaust a hosted slot.
                if "censored" not in row:
                    for repeat_inter in ([previous, inter] if previous else [inter]):
                        for rep in (2,3):
                            rr=one(a,f"ramp-veth-{repeat_inter}-{rep}","veth",200,9,repeat_inter,True)
                            results["saturation"].append(rr)
                            emit_json(result_path,results)
                            if "censored" in rr: break
                        if "censored" in rr: break
                break
            previous=inter
        else:
            results["trigger"]="none through the capped 6,667 nominal offered RPC/s; no extrapolation"
    finally:
        results["end_utc"]=utc()
        emit_json(result_path,results)
    print(f"Real Worker: {results['real_worker']}")
    print(f"Matched comparisons: {len(results['matched'])}; saturation cases: {len(results['saturation'])}")
    for r in results["matched"]+results["saturation"]:
        print(r["trial"],"nominal",r["nominal_offered_rps"],"actual",r.get("attempted_rps"),"sent",r.get("sent"),
            "accepted",r.get("accepted_rpc"),"persisted",r["persisted"],"queue_full",r.get("manager_queue_full"),
            "p99 ms",r.get("p99_ms"),"reconciled",r["reconciled"],"censored",r.get("censored"))
    if results["real_worker"]["status"]!="passed" or not all(r["reconciled"] for r in results["matched"]):
        raise SystemExit(2)

def main():
    root=argparse.ArgumentParser()
    subs=root.add_subparsers(dest="mode",required=True)
    for mode in ("iperf","runs"):
        p=subs.add_parser(mode)
        p.add_argument("--out",type=Path,required=True)
        p.add_argument("--ns",required=True)
        p.add_argument("--client",required=True)
        p.add_argument("--server",required=True)
        if mode=="iperf":
            p.add_argument("--id",required=True)
            p.add_argument("--direction",choices=["forward","reverse"],required=True)
        else:
            p.add_argument("--container",required=True)
            p.add_argument("--db-pid",type=int,required=True)
            p.add_argument("--devices",choices=["ready","unavailable"],required=True)
            p.add_argument("--refine", action="store_true")
    a=root.parse_args()
    if (a.ns,a.server,a.client)!=("ks-link-client","10.253.231.1","10.253.231.2"):
        root.error("only the dedicated namespace pair is allowed")
    a.out=a.out.resolve()
    if a.mode=="iperf":
        run_iperf(a)
    elif a.refine:
        refinement(a)
    else:
        main_runs(a)

if __name__=="__main__":
    main()
