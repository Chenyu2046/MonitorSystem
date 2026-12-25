"""Bounded, sanitized output capture and child-only lifecycle management."""
import subprocess
import threading
import time

from worker_logs import parse_line


MAX_LINE = 64 * 1024
MAX_EVENTS = 20000


class ManagedProcess:
    def __init__(self, argv, *, env, ready_line=None):
        self.process = subprocess.Popen(argv, env=env, stdin=subprocess.DEVNULL,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        start_new_session=True)
        self.ready_line = ready_line
        self.ready = threading.Event()
        self.records = []
        self.error_count = 0
        self.lock = threading.Lock()
        self.reader = threading.Thread(target=self._read, daemon=True)
        try:
            self.reader.start()
        except BaseException:
            self.process.kill()
            self.process.wait()
            self.process.stdout.close()
            raise

    @property
    def pid(self):
        return self.process.pid

    def poll(self):
        return self.process.poll()

    def _read(self):
        try:
            stream = self.process.stdout
            while True:
                raw = stream.readline(MAX_LINE + 1)
                if not raw:
                    return
                if len(raw) > MAX_LINE:
                    # Drop the entire oversized line, not fragments that might
                    # subsequently masquerade as typed evidence.
                    while raw and not raw.endswith(b"\n"):
                        raw = stream.readline(MAX_LINE + 1)
                    with self.lock:
                        self.error_count += 1
                    continue
                line = raw.decode("utf-8", errors="replace")
                if self.ready_line and line.rstrip("\r\n") == self.ready_line:
                    self.ready.set()
                try:
                    row = parse_line(line, time.monotonic_ns())
                except (KeyError, ValueError, OverflowError):
                    with self.lock:
                        self.error_count += 1
                    continue
                if row is not None:
                    with self.lock:
                        if len(self.records) >= MAX_EVENTS:
                            self.error_count += 1
                        else:
                            self.records.append(row)
        except (OSError, ValueError):
            with self.lock:
                self.error_count += 1

    def snapshot(self):
        with self.lock:
            return list(self.records), self.error_count

    def stop(self, grace_s=8):
        """Signal only our unreaped child, then wait; never use a stale PID file."""
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=grace_s)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=3)
        self.reader.join(timeout=2)
        if not self.reader.is_alive():
            self.process.stdout.close()
        else:
            # An unexpected descendant still owns the pipe. Never block the
            # experiment or signal a PID that is not a child of this run.
            with self.lock:
                self.error_count += 1
        return self.process.returncode
