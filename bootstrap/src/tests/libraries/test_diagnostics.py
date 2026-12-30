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
    shutil.copytree(repo / "libs/test", root / "test")
    # Use the actual source_location provider from std, without unrelated
    # platform-specific std facilities. The test module itself is unmodified.
    (root / "std.cb").write_text('include "source_location.cb";\n'
        'module std { module source_location { import "source_location.cb"; } }\n')
    manifest = '''version: "2026.12"
project:
  name: TestDiagnostic
defaults:
  profile: debug
profiles:
  debug:
    optimization: O0
    tests: true
  release:
    optimization: O2
    tests: false
targets:
  std:
    type: interface
    entry: std.cb
  test:
    type: interface
    entry: test/main.cb
  app:
    type: executable
    entry: app.cb
'''
    (root / "cinnabar.yaml").write_text(manifest)
    source = '''import <std::test>;
extern "C" fn puts(char* text) -> discard i32;

#["test"] fn first() {
    meta std::test::assert(true);
    std::test::assert(false) ?? { case std::test::assert_failure: yield; };
    puts("continued");
    exec std::test::assert(false) ?? { case std::test::assert_failure: yield; };
}
#["test"] fn second() {
    std::test::assert(true) ?? { case std::test::assert_failure: yield; };
    puts("second reached");
}
#["test"] fn terminal() ! std::test::assert_failure {
    std::test::assert(false);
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
        std::test::assert(false) ?? { case std::test::assert_failure: yield; };
        puts("completed setup constructed");
    }
    fn ~completed_setup() { puts("completed setup destroyed"); }
}
#["test"] fn completed_setup::child(this) { puts("completed setup child ran"); }
#["test"] class propagated_setup {
    fn propagated_setup() ! std::test::assert_failure {
        std::test::assert(false);
        puts("propagated setup should not continue");
    }
    fn ~propagated_setup() { puts("propagated setup should not destroy"); }
}
#["test"] fn propagated_setup::child(this) { puts("propagated setup child ran"); }
'''
    (root / "checks.cb").write_text(source)
    (root / "app.cb").write_text('include <test>; import <std::test>;\n'
                                 'meta if (concept { typename std::build::Tests; }) { include "checks.cb"; }\n'
                                 'fn main(i32 argc, char** argv) -> i32 { return 7; }\n')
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
        if "std::test::assert(false)" not in line or index > source.splitlines().index('#["test"] fn second() {') + 1:
            continue
        column = line.index("exec std::test::assert" if "exec std::test::assert" in line else "std::test::assert") + 1
        expected = f":{index}:{column}: assertion failed (first)"
        assert expected in result.stdout, (expected, result.stdout)
    assert "continued" in result.stdout and "second reached" in result.stdout, result.stdout
    assert "FAIL first: diagnostic failure" in result.stdout and "PASS second" in result.stdout, result.stdout
    assert "PASS first" not in result.stdout, result.stdout
    assert "FAIL terminal: raised std::test::assert_failure" in result.stdout, result.stdout
    assert "terminal should not continue" not in result.stdout, result.stdout
    assert "FAIL returned: returned returned_failure" in result.stdout, result.stdout
    assert result.stdout.count("returned payload destroyed") == 1, result.stdout
    assert "completed setup constructed" in result.stdout and "completed setup destroyed" in result.stdout, result.stdout
    assert "BLOCKED completed_setup::child" in result.stdout and "completed setup child ran" not in result.stdout, result.stdout
    assert "BLOCKED propagated_setup::child" in result.stdout, result.stdout
    assert "propagated setup should not continue" not in result.stdout and "propagated setup should not destroy" not in result.stdout and "propagated setup child ran" not in result.stdout, result.stdout
    assert subprocess.run([str(executable)], cwd=root, timeout=10).returncode == 7
    print("PASS ordinary assert reports, continues or propagates; setup diagnostics block children and destroy only completed harness lifetimes")
    # The existing target-profile predicate also excludes test-side ordinary
    # helper functions from release, so their private runtime ABI is absent.
    (root / "cinnabar.yaml").write_text(manifest.replace("profile: debug", "profile: release"))
    release = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                             cwd=root, capture_output=True, text=True, timeout=90)
    assert release.returncode == 0, (release.stdout, release.stderr)
    released = root / ".build/release" / executable.name
    release_bytes = released.read_bytes()
    assert b"__crucible_test_report_failure_v1" not in release_bytes
    assert b"Test diagnostic has no active runtime context" not in release_bytes
    run = subprocess.run([str(released)], cwd=root, capture_output=True, text=True, timeout=10,
                         env={**os.environ, "CRUCIBLE_CHECK": "1"})
    assert run.returncode == 7 and "PASS" not in run.stdout and "FAIL" not in run.stdout, run
    print("PASS release excludes the test source and its private diagnostic runtime")
    (root / "app.cb").write_text('include <test>; import <std::test>;\n'
        'fn main(i32 argc, char** argv) -> i32 { std::test::assert(true); return 7; }\n')
    unavailable = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                                 cwd=root, capture_output=True, text=True, timeout=90)
    assert unavailable.returncode != 0 and "concept constraints not satisfied" in (unavailable.stdout + unavailable.stderr), unavailable
    print("PASS ordinary requires clause rejects an assertion in the release build")
    (root / "app.cb").write_text('include <test>; import <std::test>;\n'
        'fn main(i32 argc, char** argv) -> i32 { meta std::test::assert(false); return 7; }\n')
    unavailable_meta = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                                      cwd=root, capture_output=True, text=True, timeout=90)
    assert unavailable_meta.returncode != 0 and "concept constraints not satisfied" in (unavailable_meta.stdout + unavailable_meta.stderr), unavailable_meta
    (root / "cinnabar.yaml").write_text(manifest)
    failed_meta = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                                 cwd=root, capture_output=True, text=True, timeout=90)
    assert failed_meta.returncode != 0 and "assertion failed" in (failed_meta.stdout + failed_meta.stderr), failed_meta
    print("PASS meta assertion also requires the test capability and reports a false compile-time invariant")
