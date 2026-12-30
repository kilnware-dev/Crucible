"""Drive Crucible's asynchronous manifest shell without exiting mid-build."""
import errno
import os
import re
import subprocess
import tempfile
import time
from pathlib import Path

from process_runner import Process, exit_description


# An explicit acknowledgement fence cannot be confused with a background prompt.
FENCE = b"[crucible] synchronized"
FENCED_PROMPT = re.compile(re.escape(FENCE) + rb"\r?\n.*?crucible> ", re.S)
STATUS = re.compile(rb"(?:^|crucible> )(pending|Build succeeded|Build failed|Check succeeded|Check failed|cancelled)\r?\n", re.M)


class Shell:
    def __init__(self, command, cwd=None, timeout=30, env=None):
        self.command_line = command
        self.timeout = timeout
        self.cwd = cwd
        self.env = env

    def __enter__(self):
        self.logs = tempfile.TemporaryDirectory(prefix="crucible-shell-")
        self.stdout = Path(self.logs.name) / "stdout"
        self.stderr = Path(self.logs.name) / "stderr"
        try:
            with self.stdout.open("wb") as out, self.stderr.open("wb") as err:
                self.process = Process(self.command_line, cwd=self.cwd, env=self.env,
                                       stdin=subprocess.PIPE, stdout=out, stderr=err, bufsize=0)
            self.wait_for(lambda data: b"crucible> " in data)
        except BaseException:
            self.__exit__(None, None, None)
            raise
        return self

    def __exit__(self, *_):
        try:
            if hasattr(self, "process"):
                try:
                    self.process.close_tree()
                finally:
                    try:
                        self.process.stdin.close()
                    except OSError as exc:
                        # Windows CRT may report EINVAL when closing a dead pipe.
                        if not (exc.errno == errno.EPIPE or (os.name == "nt" and exc.errno == errno.EINVAL)) or self.process.poll() is None:
                            raise
        finally:
            self.logs.cleanup()

    def output(self):
        return self.stdout.read_bytes()

    def error(self):
        return self.stderr.read_bytes()

    def failure(self, message):
        original_exit = self.process.poll()
        self.process.close_tree()
        return RuntimeError(f"{message}; shell exit: {exit_description(original_exit)}\n"
                            f"stdout:\n{self.output().decode('utf-8', errors='replace')}\n"
                            f"stderr:\n{self.error().decode('utf-8', errors='replace')}")

    def wait_for(self, condition, start=0, deadline=None):
        if deadline is None:
            deadline = time.monotonic() + self.timeout
        while True:
            data = self.output()[start:]
            if condition(data):
                return data
            if self.process.poll() is not None:
                raise self.failure("shell exited before expected output")
            if time.monotonic() >= deadline:
                raise self.failure("timed out waiting for shell output")
            time.sleep(.025)

    def send(self, command):
        try:
            data = memoryview(command.encode("utf-8") + b"\n")
            while data:
                written = self.process.stdin.write(data)
                if not written:
                    raise BrokenPipeError("shell stdin closed")
                data = data[written:]
            self.process.stdin.flush()
        except OSError as exc:
            try:
                self.process.wait(timeout=.2)
            except subprocess.TimeoutExpired:
                pass
            raise self.failure(f"could not send {command!r}") from exc

    def command(self, command, deadline=None):
        before = len(self.output())
        self.send(command + "\nsync")
        data = self.wait_for(lambda data: FENCED_PROMPT.search(data), before, deadline)
        return data.split(FENCE, 1)[0]

    def complete(self, command, target):
        deadline = time.monotonic() + self.timeout
        if command == "check":
            # A source check is synchronous and owns its selected-target result.
            # Polling the native artifact status would mistake background builds
            # for the check that was requested.
            data = self.command(f"check {target}", deadline)
            matches = STATUS.findall(data)
            if not matches or matches[-1] not in (b"Check succeeded", b"Check failed"):
                raise self.failure(f"check {target} did not complete")
            return data
        data = self.command(f"await-{command} {target}", deadline)
        while True:
            matches = STATUS.findall(data)
            if matches and matches[-1] != b"pending":
                if matches[-1] == b"cancelled":
                    raise self.failure(f"{command} {target} cancelled")
                return data
            if not matches:
                raise self.failure(f"missing status for {command} {target}")
            if time.monotonic() >= deadline:
                raise self.failure(f"{command} {target} did not complete")
            time.sleep(.05)
            data = self.command(f"status {target}", deadline)

    def finish(self):
        self.send("exit")
        try:
            self.process.wait(timeout=self.timeout)
        except subprocess.TimeoutExpired as exc:
            raise self.failure("timed out waiting for shell exit") from exc
        return subprocess.CompletedProcess(self.command_line, self.process.returncode,
                                           self.output(), self.error())


def run_shell(command, *, cwd=None, input, capture_output=True, text=False, timeout=30, env=None, allow_failure=False):
    """Run shell commands in order; wait for build/check completion before continuing."""
    # Bad manifests are also deliberately tested. Preserve their exit status.
    try:
        with Shell(command, cwd, timeout, env) as shell:
            results = []
            script = input.decode("utf-8") if isinstance(input, bytes) else input
            for line in script.splitlines():
                words = line.split()
                if not words:
                    continue
                if words[0] in ("exit", "quit"):
                    break
                if len(words) == 2 and words[0] in ("build", "check") and words[1] != "list":
                    completed = shell.complete(*words)
                    results.append(completed)
                    expected = b"Check succeeded" if words[0] == "check" else b"Build succeeded"
                    if not allow_failure and STATUS.findall(completed)[-1] != expected:
                        raise shell.failure(f"{line} failed")
                else:
                    shell.command(line)
            result = shell.finish()
            result.command_results = results
    except RuntimeError as exc:
        # A shell failing to start is not a successful check or build.
        # The failure already contains the complete transcript; avoid repeating it
        # in chained traceback output.
        raise RuntimeError(f"{command!r}: {exc}") from None
    if text:
        result.stdout = result.stdout.decode("utf-8", errors="replace").replace("\r\n", "\n")
        result.stderr = result.stderr.decode("utf-8", errors="replace").replace("\r\n", "\n")
    return result
