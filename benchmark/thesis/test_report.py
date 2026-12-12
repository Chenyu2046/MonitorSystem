import json
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, HTTPServer

import report


class ReportTest(unittest.TestCase):
    def test_paired_points_and_recovery(self):
        cut = dict(cpu_percent=80, mem_used_percent=80, disk_util_percent=80,
                   net_kib_s=1024, anomaly=.7, guard_sec=1)
        rows = [dict(timestamp={"seconds": "13"}, cpu_percent=95, anomaly_score=.8,
                     health_valid=True),
                dict(timestamp={"seconds": "22"}, cpu_percent=95, anomaly_score=.2,
                     health_valid=True),
                dict(timestamp={"seconds": "11"}, cpu_percent=95, anomaly_score=.9,
                     health_valid=True),
                dict(timestamp={"seconds": "3"}, cpu_percent=0, health_valid=False)]
        result = report.classify(rows, (0, 10, 20, 30), "cpu", cut)
        paired = [r for r in result if not r["excluded"] and r["health_ready"]]
        self.assertEqual(len(paired), 2)
        self.assertEqual(report.counts(paired, "static_alert", 10)["fp"], 1)
        self.assertEqual(report.counts(paired, "statistical_alert", 10)["fn"], 0)
        self.assertEqual(report.counts(paired, "statistical_alert", 10)["first_fault_alert_sec"], 3)
        log = ("[KernScope] timestamp_ms=2000 state=NORMAL\n"
               "[KernScope] timestamp_ms=13000 state=SUSPECT\n"
               "[KernScope] timestamp_ms=21000 state=COOLDOWN\n"
               "[KernScope] timestamp_ms=24500 state=NORMAL\n")
        timeline, recovery = report.states(log, 0, 30, 20)
        self.assertEqual([r["state"] for r in timeline],
                         ["NORMAL", "SUSPECT", "COOLDOWN", "NORMAL"])
        self.assertEqual(recovery, 4.5)

    def test_cli_archives_fixture_only(self):
        from datetime import datetime, timezone
        import time
        base = int(time.time()) - 70
        iso = lambda s: datetime.fromtimestamp(base + s, timezone.utc).isoformat()
        events = [dict(phase=phase, event=event, utc=iso(s)) for phase, event, s in [
            ("baseline", "start", 0), ("fault", "launch", 10),
            ("fault", "process_exit_observed", 30), ("recovery", "end", 50)]]
        rows = [dict(server_name="fixture", timestamp={"seconds": str(base + s)},
                     cpu_percent=cpu, health_valid=True, anomaly_score=anomaly,
                     health_score=health)
                for s, cpu, anomaly, health in ((5, 15, .01, 99), (15, 95, .95, 35),
                                                (37, 20, .02, 96))]
        incident = dict(id="42", server_name="fixture", start_time_ms=(base+14)*1000, end_time_ms=(base+29)*1000, active=False,
                        root_causes=[{"type": "CPU_SATURATION"}])

        class Fixture(BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path.startswith("/api/performance/fixture?"):
                    value = dict(records=rows, total_count=len(rows))
                elif self.path.startswith("/api/incidents?"):
                    value = dict(incidents=[incident], total_count=1)
                else:
                    self.send_error(404)
                    return
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(json.dumps(value).encode())

            def log_message(self, *_):
                pass

        with HTTPServer(("127.0.0.1", 0), Fixture) as server, tempfile.TemporaryDirectory() as temp:
            worker = threading.Thread(target=server.serve_forever, daemon=True)
            worker.start()
            try:
                run = Path(temp)
                (run / "metadata.json").write_text(json.dumps(dict(scenario="cpu", complete=True,
                                                                   phase_events=events)))
                log = run / "input-worker.log"
                log.write_text("".join(f"[KernScope] timestamp_ms={(base+s)*1000} state={state}\n"
                                       for s, state in [(2, "NORMAL"), (16, "DIAGNOSTIC"), (36, "NORMAL")]))
                args = [sys.executable, str(Path(report.__file__)), "--run", str(run), "--worker-log",
                        str(log), "--port", str(server.server_port), "--host", "fixture",
                        "--cpu", "80", "--memory", "85", "--disk", "90", "--net-kib-s", "90000",
                        "--anomaly", ".7", "--expected-root", "CPU_SATURATION"]
                subprocess.run(args, check=True, capture_output=True, timeout=8)
                summary = json.loads((run / "diagnosis/summary.json").read_text())
                self.assertEqual(summary["paired_samples"], 3)
                self.assertTrue(summary["root_cause_hit"])
                self.assertEqual(summary["back_to_normal_sec"], 6)
                alert_path = run / "alert.json"
                subprocess.run([sys.executable, str(Path(report.__file__).with_name("threshold_alert.py")),
                                "--run", str(run), "--incident-id", "42", "--metric", "cpu_percent",
                                "--out", str(alert_path)], check=True, capture_output=True, timeout=8)
                self.assertEqual(json.loads(alert_path.read_text())["observed"], 95)
            finally:
                server.shutdown()
                worker.join(timeout=3)


if __name__ == "__main__":
    unittest.main()
