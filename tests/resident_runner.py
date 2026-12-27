"""Opt-in resident batch workers with fresh compiler session per request."""
import json
from pathlib import Path
from queue import Queue, Empty
import subprocess
import tempfile
import time
from threading import Lock, Thread, local
import uuid

from process_runner import Process, exit_description


class ResidentWorker:
    VERSION = 1
    MAX_REQUESTS = 64

    def __init__(self, compiler, root, timeout):
        self.stderr = tempfile.TemporaryFile()
        self.process = None
        self.lines = Queue()
        self.requests = 0
        try:
            self.process = Process([str(compiler), "--batch-worker"], cwd=root,
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.stderr)
            self.reader = Thread(target=self._read, daemon=True)
            self.reader.start()
            ready = self._receive(timeout)
            if ready != {"version": self.VERSION, "ready": True}:
                raise RuntimeError("invalid resident compiler handshake")
        except BaseException:
            self.close()
            raise

    def _read(self):
        try:
            for line in iter(self.process.stdout.readline, b""):
                self.lines.put(line)
        finally:
            self.lines.put(None)

    def _receive(self, timeout):
        try:
            line = self.lines.get(timeout=timeout)
        except Empty as exc:
            raise RuntimeError(f"resident compiler timed out after {timeout}s") from exc
        if line is None:
            raise RuntimeError(f"resident compiler exited: {exit_description(self.process.poll())}")
        try:
            return json.loads(line)
        except (UnicodeError, ValueError) as exc:
            raise RuntimeError(f"invalid resident compiler protocol: {line[:512]!r}") from exc

    def execute(self, command, timeout):
        if len(command) != 5 or command[1] != "--batch":
            raise ValueError("resident workers only accept batch compile requests")
        self.requests += 1
        token = uuid.uuid4().hex
        message = {"version": self.VERSION, "token": token, "operation": command[2],
                   "manifest": str(Path(command[3]).resolve()), "target": command[4]}
        data = json.dumps(message).encode("ascii") + b"\n"
        if len(data) > 65536:
            raise RuntimeError("resident compiler request is too large")
        written = Queue(maxsize=1)
        deadline = time.monotonic() + timeout
        stream = self.process.stdin

        def send():
            try:
                stream.write(data)
                stream.flush()
            except (OSError, ValueError) as exc:
                written.put(exc)
            else:
                written.put(None)

        writer = Thread(target=send, daemon=True)
        writer.start()
        try:
            error = written.get(timeout=max(0, deadline - time.monotonic()))
        except Empty as exc:
            raise RuntimeError(f"resident compiler send timed out after {timeout}s") from exc
        if error is not None:
            raise RuntimeError("resident compiler request failed") from error
        reply = self._receive(max(0, deadline - time.monotonic()))
        if (not isinstance(reply, dict) or set(reply) != {"version", "token", "code", "stdout", "stderr"} or
                reply["version"] != self.VERSION or reply["token"] != token or
                type(reply["code"]) is not int or reply["code"] not in (0, 1, 2, 3)):
            raise RuntimeError("invalid or stale resident compiler response")
        try:
            stdout = bytes.fromhex(reply["stdout"])
            stderr = bytes.fromhex(reply["stderr"])
        except (TypeError, ValueError) as exc:
            raise RuntimeError("invalid resident compiler diagnostic payload") from exc
        # Any native subprocess stderr not routed through the compiler's C++
        # streams is still reported as part of this case, not discarded.
        self.stderr.seek(0)
        stderr += self.stderr.read()
        self.stderr.truncate(0)
        self.stderr.seek(0)
        return subprocess.CompletedProcess(command, reply["code"], stdout, stderr)

    def close(self):
        try:
            if self.process is not None:
                self.process.__exit__(None, None, None)
                self.process = None
        finally:
            self.stderr.close()


class Residents:
    def __init__(self, compiler, root):
        self.compiler = compiler
        self.root = root
        self.workers = set()
        self.lock = Lock()
        self.current = local()

    def _retire(self, worker):
        try:
            worker.close()
        finally:
            with self.lock:
                self.workers.discard(worker)
            self.current.worker = None

    def execute(self, command, timeout):
        worker = getattr(self.current, "worker", None)
        if worker is not None and (worker.requests >= worker.MAX_REQUESTS or worker.process.poll() is not None):
            self._retire(worker)
            worker = None
        if worker is None:
            worker = ResidentWorker(self.compiler, self.root, timeout)
            self.current.worker = worker
            with self.lock:
                self.workers.add(worker)
        try:
            return worker.execute(command, timeout)
        except BaseException:
            self._retire(worker)
            raise

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        for worker in list(self.workers):
            self._retire(worker)
