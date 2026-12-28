"""Prove actual std::execute process transport, failures and cleanup on Linux."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

driver = Path(sys.argv[1]).resolve()
source = Path(__file__).with_name("child.c").resolve()

with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    executable = root / "child executable"
    subprocess.run([os.environ.get("CC", "cc"), source, "-o", executable], check=True)

    def invoke(path, *args, **kwargs):
        return subprocess.run([driver, path, *args], cwd=root, capture_output=True,
                              timeout=15, **kwargs)

    arguments = ["", "space s", "quoted \"text\"", "slashes\\", "before\\\"quote",
                 "two\\\\\"quotes", "literal;$(touch sentinel)", "utf8-ß-雪"]
    expected = b"".join(str(len(s.encode())).encode() + b":" + s.encode().hex().encode() + b"\n"
                        for s in arguments) + b"result true 42\n"
    for _ in range(4):
        result = invoke(executable, *arguments)
        assert (result.returncode, result.stdout, result.stderr) == (0, expected, b""), result
    assert not (root / "sentinel").exists()
    streams = invoke(executable, "streams", input=b"child input\n")
    assert (streams.returncode, streams.stdout, streams.stderr) == (
        0, b"out:child input\nresult true 42\n", b"stderr inherited\n"), streams
    signaled = invoke(executable, "signal")
    assert (signaled.returncode, signaled.stdout, signaled.stderr) == (0, b"result false 15\n", b""), signaled
    nonexistent = invoke(root / "absent")
    assert (nonexistent.returncode, nonexistent.stdout, nonexistent.stderr) == (0, b"failure 3 2\n", b""), nonexistent
    inaccessible = root / "not executable"
    inaccessible.write_text("not executable")
    inaccessible.chmod(0o600)
    denied = invoke(inaccessible)
    assert (denied.returncode, denied.stdout, denied.stderr) == (0, b"failure 3 13\n", b""), denied
    relative = invoke("child executable")
    assert (relative.returncode, relative.stdout, relative.stderr) == (0, b"failure 0 0\n", b""), relative

print("PASS native process argv/exit/signal/failures/streams")
