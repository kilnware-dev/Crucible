"""Warm native builds retain exact publication and dependency fences."""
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

def run(executable, code):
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

with tempfile.TemporaryDirectory(prefix="crucible-incremental-") as directory:
    root = pathlib.Path(directory)
    (root / "cinnabar.yaml").write_text(
        'version: "2026.12"\n' +
        """default_target: app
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
    interface = product / "support.cbi"
    with Shell([str(exe), "--editor", str(root / "cinnabar.yaml")], root, 30) as shell:
        help_text = shell.command("help")
        assert b"Workspace commands" in help_text and b"help <command>" in help_text
        run_help = shell.command("help run")
        assert b"--inline" in run_help and b"without recompiling" in run_help
        info = shell.command("info")
        assert b"Target: app" in info and b"Profile: debug" in info
        cold = build(shell)
        for text in (b"Resolving dependencies for app", b"Building dependency support",
                     b"Emitting native artifact", b"2/2 | Ready app"):
            assert text in cold, cold
        run(executable, 7)
        pristine = {path: snapshot(path) for path in (executable, interface)}
        counts = {name: counters(shell, name) for name in ("app", "support")}
        warm = build(shell)
        assert b"Reused support" in warm and b"2/2 | Ready app" in warm, warm
        assert b"[compile] Emitting native artifact" not in warm, warm
        for path, state in pristine.items():
            assert snapshot(path) == state
        for name, count in counts.items():
            assert counters(shell, name) == count
        # A same-size, same-timestamp replacement is not a trusted artifact.
        old = pristine[executable]
        executable.write_bytes(bytes([old[0][0] ^ 1]) + old[0][1:])
        os.utime(executable, ns=(executable.stat().st_atime_ns, old[1]))
        build(shell)
        assert executable.read_bytes() == old[0]
        run(executable, 7)
        # Exact byte validation notices edits even if metadata is preserved.
        before = library.stat()
        library.write_text(library.read_text().replace("return 7", "return 9"))
        os.utime(library, ns=(before.st_atime_ns, before.st_mtime_ns))
        build(shell)
        run(executable, 9)
        # A private dependency added after a warm build expands the graph.
        library.write_text(
            'include <extra>; module support { include "support_api.cb"; import "support_api.cb"; }')
        (root / "support_api.cb").write_text(
            'import <extra>; export fn value() -> i32 { return addition(); }')
        build(shell)
        run(executable, 11)
        assert (product / "extra.cbi").is_file()
        assert shell.finish().returncode == 0
print("PASS exact warm artifact reuse, tamper recovery, same-metadata edits, and dependency expansion")
