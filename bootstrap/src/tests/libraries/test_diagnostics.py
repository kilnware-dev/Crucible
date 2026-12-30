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
class assert_failure {}
exec fn assert(bool condition, std::source_location where = std::source_location::current()) -> void | assert_failure {
    if (!condition) {
        __crucible_test_report_failure_v1("assertion failed", where.file_name(), where.line(), where.column(), where.function_name());
        return assert_failure();
    }
    return;
}
#["test"] fn first() {
    meta assert(true);
    discard assert(false);
    puts("continued");
    discard exec assert(false);
}
#["test"] fn second() {
    discard assert(true);
    puts("second reached");
}
#["test"] fn terminal() -> void | assert_failure {
    assert(false) ?? { case void: yield; case assert_failure failure: return $failure; };
    puts("terminal should not continue");
    return;
}
class returned_failure {
    fn returned_failure() {}
    fn ~returned_failure() { puts("returned payload destroyed"); }
}
#["test"] fn returned() -> void | returned_failure {
    return returned_failure();
}
#["test"] class completed_setup {
    fn completed_setup() {
        discard assert(false);
        puts("completed setup constructed");
    }
    fn ~completed_setup() { puts("completed setup destroyed"); }
}
#["test"] fn completed_setup::child(this) { puts("completed setup child ran"); }
#["test"] class propagated_setup {
    fn propagated_setup() ! assert_failure {
        assert(false) ?? { case void: yield; case assert_failure failure: raise $failure; };
        puts("propagated setup should not continue");
    }
    fn ~propagated_setup() { puts("propagated setup should not destroy"); }
}
#["test"] fn propagated_setup::child(this) { puts("propagated setup child ran"); }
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
        if line.strip() not in {"discard assert(false);", "discard exec assert(false);"} or index > source.splitlines().index('#["test"] fn second() {') + 1:
            continue
        column = line.index("exec assert" if "exec assert" in line else "assert") + 1
        expected = f":{index}:{column}: assertion failed (first)"
        assert expected in result.stdout, (expected, result.stdout)
    assert "continued" in result.stdout and "second reached" in result.stdout, result.stdout
    assert "FAIL first: diagnostic failure" in result.stdout and "PASS second" in result.stdout, result.stdout
    assert "PASS first" not in result.stdout, result.stdout
    assert "FAIL terminal: returned assert_failure" in result.stdout, result.stdout
    assert "terminal should not continue" not in result.stdout, result.stdout
    assert "FAIL returned: returned returned_failure" in result.stdout, result.stdout
    assert result.stdout.count("returned payload destroyed") == 1, result.stdout
    assert "completed setup constructed" in result.stdout and "completed setup destroyed" in result.stdout, result.stdout
    assert "BLOCKED completed_setup::child" in result.stdout and "completed setup child ran" not in result.stdout, result.stdout
    assert "BLOCKED propagated_setup::child" in result.stdout, result.stdout
    assert "propagated setup should not continue" not in result.stdout and "propagated setup should not destroy" not in result.stdout and "propagated setup child ran" not in result.stdout, result.stdout
    assert subprocess.run([str(executable)], cwd=root, timeout=10).returncode == 7
    print("PASS ordinary assert reports, continues or propagates; setup diagnostics block children and destroy only completed harness lifetimes")
