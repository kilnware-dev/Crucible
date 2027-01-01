"""Real offline shell: exact startup/save/Run publication and generation reclamation."""
import os
import pathlib
import re
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell

compiler = pathlib.Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="crucible-generation-shell-") as directory:
    root = pathlib.Path(directory)
    source = root / "main.cb"
    manifest = root / "cinnabar.yaml"
    manifest.write_text('version: "2026.12"\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n')
    def contents(value):
        return f"fn main(i32 argc, char** argv) -> i32 {{ return {value}; }}"
    source.write_text(contents(7))
    public = root / ".build" / "debug"
    canonical = public / ("app.exe" if os.name == "nt" else "app")
    def generations():
        return {p for p in public.glob(".crucible-exe-*") if p.suffix != ".pdb"}
    def requests(shell):
        return int(re.search(rb"artifact_requests=(\d+)", shell.command("stats app")).group(1))
    start = time.monotonic()
    with Shell([str(compiler), "--plain", "--no-lsp", str(manifest)], root, 40) as shell:
        shell.wait_for(lambda data: b"[app] Build succeeded" in data)
        cold_ms = (time.monotonic() - start) * 1000
        assert canonical.is_file()
        initial = generations()
        assert not initial, initial
        prepared = requests(shell)
        start = time.monotonic()
        assert b"Process exited with code 7" in shell.command("run --inline app")
        idle_ms = (time.monotonic() - start) * 1000
        assert generations() == initial and requests(shell) == prepared
        assert b"Build succeeded" in shell.complete("build", "app")
        assert generations() == initial and requests(shell) == prepared

        before = len(shell.output())
        source.write_text(contents(8))
        shell.wait_for(lambda data: b"[compile]" in data or b"[app] Build succeeded" in data, start=before)
        start = time.monotonic()
        assert b"Process exited with code 8" in shell.command("run --inline app")
        save_run_ms = (time.monotonic() - start) * 1000
        latest = generations()
        assert not latest, latest
        assert requests(shell) == prepared + 1
        assert b"Process exited with code 8" in shell.command("run --inline app")
        assert generations() == latest and requests(shell) == prepared + 1

        # A failed saved revision must not silently run an older canonical file.
        before = len(shell.output())
        source.write_text("fn main(i32 argc, char** argv) -> i32 { return +; }")
        shell.wait_for(lambda data: b"[app] Build failed" in data, start=before)
        error_start = len(shell.error())
        output = shell.command("run --inline app")
        assert b"Process exited with code" not in output
        assert b"Crucible:" in shell.error()[error_start:]
        assert generations() == latest
        before = len(shell.output())
        source.write_text(contents(9))
        shell.wait_for(lambda data: b"[app] Build succeeded" in data, start=before)
        assert b"Process exited with code 9" in shell.command("run --inline app")
        last = generations()
        assert not last
        # Save twice while a Run command is queued. A captured superseded
        # revision may fail or launch exactly its resolved image, never the
        # older 9. The next settled Run must use the final disk contents.
        before = len(shell.output())
        source.write_text(contents(10) + "\n" + "\n".join(
            f"fn pending_{i}() -> i32 {{ return {i}; }}" for i in range(250)))
        shell.wait_for(lambda data: b"[compile]" in data or b"[app] Build succeeded" in data, start=before)
        error_start = len(shell.error())
        before = len(shell.output())
        shell.send("run --inline app\nsync")
        source.write_text(contents(11))
        from shell_runner import FENCED_PROMPT
        raced = shell.wait_for(lambda data: FENCED_PROMPT.search(data), start=before)
        assert b"Process exited with code 9" not in raced
        assert (b"Process exited with code 10" in raced or b"Process exited with code 11" in raced or
                b"superseded or cancelled" in shell.error()[error_start:])
        deadline = time.monotonic() + 40
        import subprocess
        while time.monotonic() < deadline:
            if subprocess.run([str(canonical)], cwd=root, capture_output=True).returncode == 11:
                break
            time.sleep(.025)
        else:
            raise shell.failure("final rapid save did not publish")
        assert b"Process exited with code 11" in shell.command("run --inline app")
        assert not generations()
        settled = requests(shell)
        assert shell.finish().returncode == 0
    assert not generations(), "canonical output must never create numbered images"
    assert canonical.is_file()
    with Shell([str(compiler), "--plain", "--no-lsp", str(manifest)], root, 40) as shell:
        shell.wait_for(lambda data: b"[app] Build succeeded" in data)
        # Default proofs must be established afresh after daemon restart;
        # the persistent receipt cache intentionally is not a proof witness.
        assert requests(shell) == 1, "proof-enabled reopen must establish one fresh native build"
        assert b"Process exited with code 11" in shell.command("run --inline app")
        assert requests(shell) == 1
        assert shell.finish().returncode == 0
    assert not generations()
print(f"PASS exact shell publication, no stale launch, warm restore, no duplicate generation. Cold {cold_ms:.2f} ms; idle Run {idle_ms:.2f} ms; active save/Run {save_run_ms:.2f} ms; final native requests {settled}.")

# A saved static library may be pending before its consumer receives a new
# revision. Run must wait through that exact prerequisite, not use old bytes.
with tempfile.TemporaryDirectory(prefix="crucible-generation-dependency-") as directory:
    root = pathlib.Path(directory)
    source = root / "base.cb"
    manifest = root / "cinnabar.yaml"
    manifest.write_text('version: "2026.12"\ndefault_target: app\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n  base:\n    type: static\n    entry: base.cb\n')
    (root / "main.cb").write_text("include <base>; import <base>; fn main(i32 argc, char** argv) -> i32 { return value(); }")
    def library(value, padding=0):
        helpers = "\n".join(f"fn pending_{i}() -> i32 {{ return {i}; }}" for i in range(padding))
        return f"module base {{ export fn value() -> i32 {{ return {value}; }} {helpers} }}"
    source.write_text(library(7))
    with Shell([str(compiler), "--plain", "--no-lsp", str(manifest)], root, 40) as shell:
        shell.wait_for(lambda data: b"[app] Build succeeded" in data)
        assert b"Process exited with code 7" in shell.command("run --inline app")
        prepared = requests(shell)
        before = len(shell.output())
        source.write_text(library(9, 250))
        shell.wait_for(lambda data: b"[compile]" in data or b"[base] Build succeeded" in data, start=before)
        assert b"Process exited with code 9" in shell.command("run --inline app")
        assert requests(shell) == prepared + 1
        before = len(shell.output())
        source.write_text("module base { export fn value() -> i32 { return +; } }")
        shell.wait_for(lambda data: b"[base] Build failed" in data, start=before)
        error_start = len(shell.error())
        assert b"Process exited with code" not in shell.command("run --inline app")
        assert b"Crucible:" in shell.error()[error_start:]
        before = len(shell.output())
        source.write_text(library(10, 250))
        shell.wait_for(lambda data: b"[compile]" in data or b"[base] Build succeeded" in data, start=before)
        error_start = len(shell.error())
        before = len(shell.output())
        shell.send("run --inline app\nsync")
        source.write_text(library(11))
        from shell_runner import FENCED_PROMPT
        raced = shell.wait_for(lambda data: FENCED_PROMPT.search(data), start=before)
        assert b"Process exited with code 9" not in raced
        assert (b"Process exited with code 10" in raced or b"Process exited with code 11" in raced or
                b"superseded or cancelled" in shell.error()[error_start:] or
                b"Required build is not ready" in shell.error()[error_start:])
        canonical = root / ".build" / "debug" / ("app.exe" if os.name == "nt" else "app")
        import subprocess
        deadline = time.monotonic() + 40
        while time.monotonic() < deadline:
            if subprocess.run([str(canonical)], cwd=root, capture_output=True).returncode == 11:
                break
            time.sleep(.025)
        else:
            raise shell.failure("final rapid dependency save did not publish")
        assert b"Process exited with code 11" in shell.command("run --inline app")
        assert shell.finish().returncode == 0
print("PASS prerequisite fence: changed library, failed library, rapid superseding library saves.")
