"""Ordinary phase-aware assert calls reporting through one generic test-runtime ABI."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

if os.name != "nt":
    import resource
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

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
    proofs: false
    tests: true
  runtime:
    optimization: O0
    proofs: false
    tests: false
  release:
    optimization: O2
    proofs: false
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
    source = '''import <test>;
extern "C" fn puts(char* text) -> discard i32;

#["test"] fn first() {
    meta assert(true);
    assert(false) ?? { case assert_failure: yield; };
    puts("continued");
    exec assert(false) ?? { case assert_failure: yield; };
}
#["test"] fn second() {
    assert(true) ?? { case assert_failure: yield; };
    puts("second reached");
}
#["test"] fn terminal() ! assert_failure {
    assert(false);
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
        assert(false) ?? { case assert_failure: yield; };
        puts("completed setup constructed");
    }
    fn ~completed_setup() { puts("completed setup destroyed"); }
}
#["test"] fn completed_setup::child(this) { puts("completed setup child ran"); }
#["test"] class propagated_setup {
    fn propagated_setup() ! assert_failure {
        assert(false);
        puts("propagated setup should not continue");
    }
    fn ~propagated_setup() { puts("propagated setup should not destroy"); }
}
#["test"] fn propagated_setup::child(this) { puts("propagated setup child ran"); }
'''
    (root / "checks.cb").write_text(source)
    (root / "app.cb").write_text('include <std>; import <std>; include <test>; import <test>;\n'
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
        if "assert(false)" not in line or index > source.splitlines().index('#["test"] fn second() {') + 1:
            continue
        column = line.index("exec assert" if "exec assert" in line else "assert") + 1
        expected = f":{index}:{column}: assertion failed (first)"
        assert expected in result.stdout, (expected, result.stdout)
    assert "continued" in result.stdout and "second reached" in result.stdout, result.stdout
    assert "FAIL first: diagnostic failure" in result.stdout and "PASS second" in result.stdout, result.stdout
    assert "PASS first" not in result.stdout, result.stdout
    assert "FAIL terminal: raised assert_failure" in result.stdout, result.stdout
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
    # In a non-test build assert is an ordinary void runtime function. It
    # remains enabled in O2/release; the test diagnostic ABI is not invoked.
    runtime_source = '''include <std>; import <std>; include <test>; import <test>;
fn main(i32 argc, char** argv) -> i32 {
    meta assert(true);
    assert(argc == 1);
    return 7;
}
'''
    (root / "app.cb").write_text(runtime_source)
    for profile in ("runtime", "release"):
        (root / "cinnabar.yaml").write_text(manifest.replace("profile: debug", "profile: " + profile))
        built = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                               cwd=root, capture_output=True, text=True, timeout=90)
        assert built.returncode == 0, (built.stdout, built.stderr)
        binary = root / ".build" / profile / executable.name
        passed = subprocess.run([str(binary)], cwd=root, capture_output=True, text=True, timeout=10)
        assert passed.returncode == 7 and "assertion failed" not in passed.stdout, passed
        failed = subprocess.run([str(binary), "fail"], cwd=root, capture_output=True, text=True, timeout=10)
        assert failed.returncode not in (0, 7) and "app.cb:4:5: assertion failed (main)" in failed.stdout, failed
        assert "Test diagnostic has no active runtime context" not in failed.stdout, failed
        if os.name != "nt":
            import signal
            assert failed.returncode == -signal.SIGABRT, failed
        print("PASS ordinary assertion stays enabled and aborts in " + profile)

    disabled = manifest.replace("profile: debug", "profile: release")
    disabled = disabled.replace("targets:\n", "platforms:\n  host:\n    triple: host\n    types:\n      - test::no_assert\ntargets:\n")
    (root / "cinnabar.yaml").write_text(disabled)
    (root / "app.cb").write_text('include <test>; import <test>;\n'
        'extern "C" fn puts(char* text) -> discard i32;\n'
        'fn condition() -> bool { puts("argument evaluated"); return false; }\n'
        'fn main(i32 argc, char** argv) -> i32 { exec assert(condition()); return 7; }\n')
    disabled_build = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                                    cwd=root, capture_output=True, text=True, timeout=90)
    assert disabled_build.returncode == 0, (disabled_build.stdout, disabled_build.stderr)
    disabled_run = subprocess.run([str(released)], cwd=root, capture_output=True, text=True, timeout=10)
    assert disabled_run.returncode == 7 and "argument evaluated" in disabled_run.stdout and "assertion failed" not in disabled_run.stdout, disabled_run
    assert b"assertion failed" not in released.read_bytes()
    print("PASS test::no_assert disables only the runtime check, not evaluation of ordinary call arguments")

    (root / "cinnabar.yaml").write_text(disabled.replace("profile: release", "profile: debug"))
    (root / "app.cb").write_text('include <test>; import <test>;\n'
                                 'meta if (concept { typename std::build::Tests; }) { include "checks.cb"; }\n'
                                 'fn main(i32 argc, char** argv) -> i32 { return 7; }\n')
    marked_tests = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                                  cwd=root, capture_output=True, text=True, timeout=90)
    assert marked_tests.returncode == 0, (marked_tests.stdout, marked_tests.stderr)
    marked_run = subprocess.run([str(executable)], cwd=root, capture_output=True, text=True, timeout=10,
                                env={**os.environ, "CRUCIBLE_CHECK": "1"})
    assert marked_run.returncode == 1 and "FAIL terminal: raised assert_failure" in marked_run.stdout and "PASS second" in marked_run.stdout, marked_run
    print("PASS test::no_assert does not disable raised test assertion failures")

    # The disable marker governs runtime checks only. Meta assertion remains
    # a compile-time invariant in both normal and test builds.
    (root / "app.cb").write_text('include <test>; import <test>;\n'
        'fn main(i32 argc, char** argv) -> i32 { meta assert(false); return 7; }\n')
    for selected_manifest in (manifest, manifest.replace("profile: debug", "profile: release"), disabled):
        (root / "cinnabar.yaml").write_text(selected_manifest)
        failed_meta = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                                     cwd=root, capture_output=True, text=True, timeout=90)
        assert failed_meta.returncode != 0 and "assertion failed" in (failed_meta.stdout + failed_meta.stderr), failed_meta
    print("PASS false compile-time assertion diagnoses in test, release, and runtime-disabled builds")
