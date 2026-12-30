"""Automatic workspace builds retain exact publication and resume receipts."""
import os
import pathlib
import re
import sys
import shutil
import subprocess
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell, STATUS

exe = pathlib.Path(sys.argv[1]).resolve()


def build(shell):
    report = shell.complete("build", "app")
    assert STATUS.findall(report)[-1] == b"Build succeeded", report
    return report


def run_published(executable, code):
    # Execute a copy so Windows process image locks do not interfere with
    # a subsequent replacement of the published executable.
    with tempfile.TemporaryDirectory(prefix="crucible-incremental-run-") as directory:
        image = pathlib.Path(directory) / executable.name
        shutil.copy2(executable, image)
        assert subprocess.run([str(image)], timeout=15).returncode == code


def snapshot(path):
    return path.read_bytes(), path.stat().st_mtime_ns


def counters(shell, target):
    text = shell.command(f"stats {target}")
    return tuple(int(re.search(key + rb"=(\d+)", text).group(1))
                 for key in (b"validation_count", b"artifact_requests"))


def await_background(shell, successes, failures=(), start=0):
    # Observe asynchronous workspace announcements; never request a build
    # or check as part of waiting for disk changes or warm restoration.
    expected = [f"[{target}] Build succeeded".encode() for target in successes]
    expected += [f"[{target}] Build failed".encode() for target in failures]
    return shell.wait_for(lambda data: all(item in data for item in expected), start=start)


def assert_launch_only(shell, code, targets):
    counts = {name: counters(shell, name) for name in targets}
    report = shell.command("run --inline app")
    assert f"Process exited with code {code}".encode() in report, report
    assert {name: counters(shell, name) for name in targets} == counts


with tempfile.TemporaryDirectory(prefix="crucible-incremental-") as directory:
    root = pathlib.Path(directory)
    (root / "cinnabar.yaml").write_text(
        'version: "2026.12"\n' +
        """default_target: app
profiles:
  debug:
    optimization: O0
    proofs: false
targets:
  app:
    type: executable
    entry: app.cb
  support:
    type: static
    entry: support.cb
  extra:
    type: static
    entry: extra.cb
  unrelated:
    type: static
    entry: unrelated.cb
""")
    (root / "app.cb").write_text(
        "include <support>; import <support>; fn main(i32 argc, char** argv) -> i32 { return value(); }")
    library = root / "support.cb"
    library.write_text("module support { export fn value() -> i32 { return 7; } }")
    (root / "extra.cb").write_text("module extra { export fn addition() -> i32 { return 11; } }")
    (root / "unrelated.cb").write_text("fn broken() -> i32 { return +; }")
    product = root / ".build" / "debug"
    executable = product / ("app.exe" if sys.platform == "win32" else "app")
    extension = ".lib" if sys.platform == "win32" else ".a"
    usable = ("app", "support", "extra")
    targets = (*usable, "unrelated")
    products = (executable, product / "support.cbi", product / ("support" + extension),
                product / "extra.cbi", product / ("extra" + extension))
    command = [str(exe), "--editor", str(root / "cinnabar.yaml")]

    with Shell(command, root, 30) as shell:
        help_text = shell.command("help")
        assert b"Workspace commands" in help_text and b"help <command>" in help_text
        run_help = shell.command("help run")
        assert b"--inline" in run_help and b"without recompiling" in run_help
        info = shell.command("info")
        assert b"Target: app" in info and b"Profile: debug" in info

        # Automatic workspace open builds all usable targets and reports
        # an independent failing target without blocking the application.
        await_background(shell, usable, ("unrelated",))
        assert all(path.is_file() for path in products)
        run_published(executable, 7)
        cold_counts = {name: counters(shell, name) for name in usable}
        assert all(validation > 0 and emission > 0 for validation, emission in cold_counts.values()), cold_counts
        assert counters(shell, "unrelated")[0] > 0
        assert_launch_only(shell, 7, targets)

        pristine = {path: snapshot(path) for path in products}
        warm = build(shell)
        assert b"[compile] Emitting native artifact" not in warm, warm
        assert {path: snapshot(path) for path in products} == pristine
        assert {name: counters(shell, name) for name in usable} == cold_counts

        # Explicit Build repairs a same-size, same-timestamp replacement
        # using still-current private bytes rather than trusting metadata.
        old = pristine[executable]
        executable.write_bytes(bytes([old[0][0] ^ 1]) + old[0][1:])
        os.utime(executable, ns=(executable.stat().st_atime_ns, old[1]))
        build(shell)
        assert executable.read_bytes() == old[0]
        run_published(executable, 7)
        assert_launch_only(shell, 7, targets)

        # The disk poll must notice exact-byte source changes even when
        # size and mtime are preserved. No explicit Build follows this save.
        start = len(shell.output())
        before = library.stat()
        library.write_text(library.read_text().replace("return 7", "return 9"))
        os.utime(library, ns=(before.st_atime_ns, before.st_mtime_ns))
        after = library.stat()
        assert (after.st_size, after.st_mtime_ns) == (before.st_size, before.st_mtime_ns)
        await_background(shell, ("support", "app"), start=start)
        run_published(executable, 9)
        assert counters(shell, "support")[1] > cold_counts["support"][1]
        assert counters(shell, "app")[1] > cold_counts["app"][1]
        assert counters(shell, "extra") == cold_counts["extra"]
        assert_launch_only(shell, 9, targets)

        # A newly saved private dependency expands the disk graph
        # automatically, including its transitive consumer.
        start = len(shell.output())
        (root / "support_api.cb").write_text(
            'import <extra>; export fn value() -> i32 { return addition(); }')
        library.write_text(
            'include <extra>; module support { include "support_api.cb"; import "support_api.cb"; }')
        await_background(shell, ("support", "app"), start=start)
        run_published(executable, 11)
        assert_launch_only(shell, 11, targets)
        final = {path: snapshot(path) for path in products}
        assert shell.finish().returncode == 0

    # Restart the interactive process. Exact persistent receipts restore
    # usable products without validation/codegen; the independent failure
    # is still reported because it has no successful publication receipt.
    with Shell(command, root, 30) as shell:
        await_background(shell, usable, ("unrelated",))
        resumed = {name: counters(shell, name) for name in usable}
        assert resumed == {name: (0, 0) for name in usable}, resumed
        assert {path: snapshot(path) for path in products} == final
        assert_launch_only(shell, 11, targets)
        assert shell.finish().returncode == 0

print("PASS automatic startup/save/resume, launch-only Run, exact tamper repair and dependency expansion")
