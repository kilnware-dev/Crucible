"""Integration of independent manifest workspaces, disk revisions and artifacts.

The former daemon CLI is no longer a public entry point. Editor overlays,
stale editor revisions and framed IPC remain covered by coordinator.cpp and
lsp.py; this test exercises the current shell process boundary.
"""
import pathlib
import re
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell, STATUS

exe = pathlib.Path(sys.argv[1]).resolve()
native = "--native" in sys.argv[2:]
good = "fn main(i32 argc, char** argv) -> i32 { return 0; }"
bad = "fn main(i32 argc, char** argv) -> i32 { return 0 }"


def fixture(root):
    root.mkdir()
    (root / "cinnabar.yaml").write_text(
        'version: "2026.12"\ntargets:\n  app:\n    entry: main.cb\n'
    )
    (root / "main.cb").write_text(good)


def endpoint(shell):
    return re.search(rb"LSP endpoint: ([^\r\n]+)", shell.output()).group(1)


def success(shell, command):
    status = shell.complete(command, "app")
    assert STATUS.findall(status)[-1] == b"Build succeeded", status


def edit_and_wait(shell, path, source, expected):
    before = len(shell.output())
    path.write_text(source)
    return shell.wait_for(lambda data: b"[app] " + expected in data or
                          (not native and expected == b"Check succeeded" and
                           b"[app] Build succeeded" in data), before)


with tempfile.TemporaryDirectory(prefix="crucible-it-") as directory:
    root = pathlib.Path(directory)
    first, second = root / "first", root / "second"
    fixture(first)
    fixture(second)
    entry, sibling = first / "main.cb", first / "sibling.cb"
    completion = b"Build succeeded" if native else b"Check succeeded"

    with Shell([str(exe)], first, 30) as shell:
        success(shell, "build" if native else "check")
        initial = shell.command("stats app")
        assert b"files parsed: 1" in initial, initial
        failed = edit_and_wait(shell, entry, bad, b"Build failed")
        assert b"CAT1001" in failed or b"CAT1001" in shell.command("status app"), failed
        edit_and_wait(shell, entry, good, completion)

        edit_and_wait(shell, entry, 'include "sibling.cb"; ' + good, b"Build failed")
        before = len(shell.output())
        sibling.write_text("fn helper() -> i32 { return 1; }")
        shell.wait_for(lambda data: b"[app] " + completion in data or
                       (not native and b"[app] Build succeeded" in data), before)
        stats = shell.command("stats app")
        parsed = int(re.search(rb"files parsed: (\d+)", stats).group(1))
        reused = int(re.search(rb"syntax trees reused: (\d+)", stats).group(1))
        assert parsed + reused == 2, stats
        before = len(shell.output())
        sibling.unlink()
        shell.wait_for(lambda data: b"[app] Build failed" in data, before)
        edit_and_wait(shell, entry, good, completion)

        # The current process owns a private endpoint, unlike the retired
        # singleton CLI daemon. A second workspace cannot change its state.
        with Shell([str(exe)], second, 30) as other:
            assert endpoint(other) != endpoint(shell)
            success(other, "build" if native else "check")
            assert other.finish().returncode == 0
        success(shell, "build" if native else "check")

        if native:
            first_stats = shell.command("stats app")
            success(shell, "build")
            second_stats = shell.command("stats app")
            assert re.search(rb"artifact_requests=(\d+)", first_stats).group(1) == re.search(
                rb"artifact_requests=(\d+)", second_stats).group(1), (first_stats, second_stats)
            run = shell.command("run --inline app")
            assert b"Process exited with code 0" in run, run
            edit_and_wait(shell, entry, bad, b"Build failed")
            run = shell.command("run --inline app")
            assert b"Build failed" in run and b"Process exited with code" not in run, run

        original_endpoint = endpoint(shell)
        assert shell.finish().returncode == 0
    # Fresh process sees the current on-disk input, not a stale prior success.
    with Shell([str(exe)], first, 30) as restarted:
        assert endpoint(restarted) != original_endpoint
        if native:
            status = restarted.complete("check", "app")
            assert STATUS.findall(status)[-1] == b"Build failed", status
        entry.write_text(good)
        success(restarted, "build" if native else "check")
        assert restarted.finish().returncode == 0
    print("PASS independent workspaces, disk revisions, source registration, restart and current artifacts")
