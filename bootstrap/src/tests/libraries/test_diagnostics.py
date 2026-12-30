"""Ordinary phase-aware assert calls reporting through one generic test-runtime ABI."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[4]
with tempfile.TemporaryDirectory(prefix="crucible-test-diagnostic-") as temporary:
    root = pathlib.Path(temporary)
    shutil.copyfile(repo / "libs/std/source_location.cb", root / "source_location.cb")
    (root / "cinnabar.yaml").write_text('''version: "2026.12"
project:
  name: TestDiagnostic
profiles:
  debug:
    optimization: O0
    tests: true
targets:
  app:
    type: executable
    entry: app.cb
''')
    source = '''include "source_location.cb";
import "source_location.cb";
extern "C" fn __crucible_test_report_failure_v1(char* message, char* file, usize line, usize column, char* function_name);
extern "C" fn puts(char* text) -> discard i32;

meta fn assert(bool condition) {
    if (!condition) { #error("meta assertion failed"); }
}
exec fn assert(bool condition, std::source_location where = std::source_location::current()) {
    if (!condition) {
        __crucible_test_report_failure_v1("assertion failed", where.file_name(), where.line(), where.column(), where.function_name());
    }
}
#["test"] fn first() {
    meta assert(true);
    assert(false);
    puts("continued");
    exec assert(false);
}
#["test"] fn second() {
    assert(true);
    puts("second reached");
}
fn main(i32 argc, char** argv) -> i32 { return 7; }
'''
    (root / "app.cb").write_text(source)
    build = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                           cwd=root, capture_output=True, text=True, timeout=90)
    assert build.returncode == 0, (build.stdout, build.stderr)
    executable = root / ".build/debug/app"
    if sys.platform == "win32":
        executable = executable.with_suffix(".exe")
    result = subprocess.run([str(executable)], cwd=root, capture_output=True, text=True, timeout=10,
                            env={**os.environ, "CRUCIBLE_CHECK": "1"})
    assert result.returncode == 1, (result.returncode, result.stdout, result.stderr)
    for index, line in enumerate(source.splitlines(), 1):
        if line.strip() not in {"assert(false);", "exec assert(false);"}:
            continue
        column = len(line) - len(line.lstrip()) + 1
        expected = f":{index}:{column}: assertion failed (first)"
        assert expected in result.stdout, (expected, result.stdout)
    assert "continued" in result.stdout and "second reached" in result.stdout, result.stdout
    assert "FAIL first: diagnostic failure" in result.stdout and "PASS second" in result.stdout, result.stdout
    assert "PASS first" not in result.stdout, result.stdout
    assert subprocess.run([str(executable)], cwd=root, timeout=10).returncode == 7
    print("PASS ordinary assert reports exact call sites, continues and fails only its current test")
