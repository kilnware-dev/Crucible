"""The explicit offline shell remains fully interactive without opening a socket."""
import pathlib
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from process_runner import run_process
from shell_runner import Shell

compiler = pathlib.Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory(prefix="crucible-no-lsp-") as directory:
    root = pathlib.Path(directory)
    manifest = root / "cinnabar.yaml"
    manifest.write_text('version: "2026.12"\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n', encoding="utf-8")
    (root / "main.cb").write_text("fn main(i32 argc, char** argv) -> i32 { return 7; }", encoding="utf-8")
    for args in (["--plain", "--no-lsp", str(manifest)], ["--no-lsp", "--plain"]):
        with Shell([str(compiler), *args], cwd=root, timeout=30) as shell:
            shell.wait_for(lambda data: b"[app] Build succeeded" in data or b"[app] Check succeeded" in data)
            assert b"Build succeeded" in shell.complete("build", "app")
            assert b"Process exited with code 7" in shell.command("run --inline app")
            result = shell.finish()
            assert result.returncode == 0 and b"LSP endpoint:" not in result.stdout and b"MCP workspace:" not in result.stdout, result
    invalid = run_process([str(compiler), "--editor", str(manifest), "--no-lsp"], cwd=root, capture_output=True, timeout=10)
    assert invalid.returncode == 2 and b"Usage:" in invalid.stderr
    help_result = run_process([str(compiler), "--help"], cwd=root, capture_output=True, timeout=10)
    assert help_result.returncode == 0 and b"--no-lsp" in help_result.stdout
print("PASS explicit no-LSP interactive shell, flag composition, build/run and editor conflict")
