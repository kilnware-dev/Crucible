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
        diagnostic = b"main.cb(1,50): error CAT1003: unexpected token '}'; expected ';' while parsing return statement"
        observed = failed if diagnostic in failed else shell.command("status app")
        assert diagnostic in observed and len(re.findall(rb": error CAT\d+:", observed)) == 1, observed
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

# The native test mode is a launch choice of the same configured executable.
# This is an integration test of the launcher, not a second language-test harness.
if native:
    with tempfile.TemporaryDirectory(prefix="crucible-native-tests-") as directory:
        root = pathlib.Path(directory)
        (root / "cinnabar.yaml").write_text(
            'version: "2026.12"\nprofiles:\n  debug:\n    optimization: O0\n    tests: true\n'
            '  release:\n    optimization: O2\n    tests: false\n'
            'platforms:\n  host:\n    triple: host\n  foreign:\n    triple: ' +
            ('x86_64-pc-linux-gnu' if sys.platform == 'win32' else 'x86_64-pc-windows-msvc') + '\n'
            'targets:\n  app:\n    entry: main.cb\n  empty:\n    entry: empty.cb\n'
        )
        (root / "empty.cb").write_text('fn main(i32 argc, char** argv) -> i32 { return 91; }')
        (root / "main.cb").write_text('''
extern "C" fn getenv(char* name) -> char*;
class test_failure {}
mut i32 destroyed = 0;
mut i32 member_destroyed = 0;
template<typename value_t> class failure_member {
    fn ~failure_member() { member_destroyed += 1; }
}
class owned_failure {
    failure_member<i32> member;
    fn ~owned_failure() { destroyed += 1; }
}
template<u08 value> class distinct_failure {}
#["test"]
fn passes() -> void ! test_failure;
fn passes() -> void ! test_failure {
    if (getenv("CRUCIBLE_CHECK") != nullptr) { raise test_failure(); }
}
namespace sample {
    #["test": false]
    fn fails() -> void ! owned_failure | i32 { raise owned_failure(); }
}
#["test"]
fn scalar_failure() -> void ! owned_failure | i32 { raise 7; }
#["test"]
fn inferred_failure() -> void ! var { raise test_failure(); }
#["test"]
fn distinct_one() -> void ! distinct_failure<1> { raise distinct_failure<1>(); }
#["test"]
fn distinct_two() -> void ! distinct_failure<2> { raise distinct_failure<2>(); }
#["test": "metadata"]
fn runs_after_failure() -> void ! test_failure {
    if (destroyed != 1 || member_destroyed != 1) { raise test_failure(); }
}
#["ordinary"]
fn excluded() -> bool { return false; }
namespace helper { fn main() -> i32 { return 7; } }
fn main(i32 argc, char** argv) -> i32;
fn main(i32 argc, char** argv) -> i32 { return helper::main(); }
''')
        with Shell([str(exe)], root, 30) as shell:
            # test itself prepares the target, with no preceding build.
            first = shell.command("test app")
            assert b"PASS passes" in first and b"FAIL sample::fails: raised owned_failure" in first, first
            assert b"FAIL scalar_failure: raised i32" in first and b"FAIL inferred_failure: raised test_failure" in first, first
            assert b"FAIL distinct_one: raised distinct_failure<u08:0x01>" in first, first
            assert b"FAIL distinct_two: raised distinct_failure<u08:0x02>" in first, first
            assert first.count(b"declared at ") == 5, first
            assert b"PASS runs_after_failure" in first and b"Process exited with code 1" in first, first
            assert b"[crucible] Test failed" in first, first
            before = shell.command("stats app")
            semantic = shell.command("check app")
            assert b"Check succeeded" in semantic and b"PASS " not in semantic and b"Process exited with code" not in semantic, semantic
            statically_checked = shell.command("stats app")
            assert re.search(rb"artifact_requests=(\d+)", before).group(1) == re.search(
                rb"artifact_requests=(\d+)", statically_checked).group(1), (before, statically_checked)
            repeat = shell.command("test")  # selected target works without an argument
            assert b"PASS passes" in repeat and b"Process exited with code 1" in repeat, repeat
            ordinary = shell.command("run --inline app")
            assert b"Process exited with code 7" in ordinary and b"PASS passes" not in ordinary, ordinary
            checked = shell.command("run --tests app")
            assert b"PASS passes" in checked, checked
            assert b"FAIL sample::fails: raised owned_failure" in checked, checked
            assert b"FAIL scalar_failure: raised i32" in checked and b"FAIL inferred_failure: raised test_failure" in checked, checked
            assert b"PASS runs_after_failure" in checked, checked
            assert b"FAIL excluded" not in checked, checked
            assert checked.count(b"PASS passes") == 1, checked
            assert b"Process exited with code 1" in checked, checked
            import os
            import subprocess
            binary = root / ".build" / "debug" / ("app.exe" if os.name == "nt" else "app")
            for marker in ("0", "", "unexpected"):
                environment = dict(os.environ, CRUCIBLE_CHECK=marker)
                executed = subprocess.run([str(binary)], env=environment, capture_output=True, timeout=30)
                assert executed.returncode == 7 and b"PASS passes" not in executed.stdout, executed
            after = shell.command("stats app")
            assert re.search(rb"artifact_requests=(\d+)", before).group(1) == re.search(
                rb"artifact_requests=(\d+)", after).group(1), (before, after)
            # Current source failures must never launch previously published tests.
            entry = root / "main.cb"
            original = entry.read_text()
            entry.write_text(original + '\nfn incompatible( -> void {}\n')
            invalid = shell.command("test app")
            assert b"Build failed" in invalid and b"Tests not run" in invalid, invalid
            assert b"PASS passes" not in invalid and b"Process exited with code" not in invalid, invalid
            changed_source = original.replace(
                "if (destroyed != 1 || member_destroyed != 1) { raise test_failure(); }",
                "raise test_failure();")
            assert changed_source != original
            entry.write_text(changed_source)
            changed = shell.command("test app")
            assert b"FAIL runs_after_failure" in changed and b"PASS runs_after_failure" not in changed, changed
            entry.write_text(original)
            empty = shell.command("test empty")
            assert b"No tests discovered" in empty and b"Process exited with code 0" in empty, empty
            assert b"[crucible] Test passed" in empty and b"Process exited with code 91" not in empty, empty
            shell.command("platform foreign")
            error_offset = len(shell.error())
            foreign = shell.command("test app")
            assert b"cross-target execution is not supported" in shell.error()[error_offset:], foreign
            assert b"Process exited with code" not in foreign, foreign
            shell.command("platform host")
            shell.command("profile release")
            semantic = shell.command("check app")
            assert b"PASS " not in semantic and b"Process exited with code" not in semantic, semantic
            error_offset = len(shell.error())
            disabled_test = shell.command("test app")
            assert b"test execution requires an executable or library target and tests: true" in shell.error()[error_offset:], disabled_test
            assert b"Process exited with code" not in disabled_test
            success(shell, "build")
            error_offset = len(shell.error())
            disabled = shell.command("run --tests app")
            errors = shell.error()[error_offset:]
            assert b"test execution requires tests: true" in errors, (disabled, errors)
            assert b"Process exited with code" not in disabled, disabled
            ordinary = shell.command("run --inline app")
            assert b"Process exited with code 7" in ordinary, ordinary
            assert shell.finish().returncode == 0


# A shared artifact has no application main. The child process loads the
# same published library; invoking tests must not relink it or run a stale copy.
if native:
    import hashlib
    import os
    with tempfile.TemporaryDirectory(prefix="crucible-library-tests-") as directory:
        root = pathlib.Path(directory)
        (root / "cinnabar.yaml").write_text(
            'version: "2026.12"\nprofiles:\n  debug:\n    optimization: O0\n    tests: true\n'
            '  release:\n    optimization: O2\n    tests: false\n'
            '  optimized_checks:\n    optimization: O2\n    tests: true\n'
            'platforms:\n  host:\n    triple: host\n    types:\n      - std::build::Tests\n'
            'targets:\n  lib:\n    type: shared\n    entry: library.cb\n'
        )
        source = root / "library.cb"
        good_library = '''
export extern "C" fn answer() -> i32 { return 7; }
meta if (concept { typename std::build::Tests; }) { include "checks.cb"; }
'''
        checks = root / "checks.cb"
        good_checks = '''
export extern "C" fn test_only_mock() -> i32 { return 7; }
fn private_helper() -> i32 { return test_only_mock(); }
class test_failure {}
#["test"] fn passes() -> void ! test_failure { if (private_helper() != 7) { raise test_failure(); } }
#["test"] fn fails() -> void ! test_failure { raise test_failure(); }
#["test"] fn after_failure() -> void {}
extern "C" fn fopen(char* name, char* mode) -> void*;
extern "C" fn fclose(void* file) -> i32;
extern "C" fn puts(char* text) -> i32;
extern "C" fn fflush(void* file) -> i32;
#["test"] fn captured_image() -> void {
    void* trigger = fopen("hold_check", "rb");
    if (trigger == nullptr) { return; }
    discard fclose(trigger);
    discard puts("SNAPSHOT_READY");
    discard fflush(nullptr);
    while (true) {
        void* release = fopen("release_check", "rb");
        if (release != nullptr) {
            discard fclose(release);
            return;
        }
    }
}
'''
        source.write_text(good_library)
        checks.write_text(good_checks)
        extension = ".dll" if os.name == "nt" else ".so"
        with Shell([str(exe)], root, 30) as shell:
            first = shell.command("test lib")
            assert b"PASS passes" in first and b"FAIL fails" in first and b"PASS after_failure" in first, first
            assert b"Process exited with code 1" in first and b"[crucible] Test failed" in first, first
            before = shell.command("stats lib")
            repeat = shell.command("test lib")
            assert b"PASS passes" in repeat and b"Process exited with code 1" in repeat, repeat
            binary = root / ".build" / "debug" / ("lib" + extension)
            digest = hashlib.sha256(binary.read_bytes()).digest()
            checked = shell.command("test lib")
            assert b"PASS passes" in checked and b"FAIL fails" in checked and b"PASS after_failure" in checked, checked
            assert b"Process exited with code 1" in checked, checked
            assert hashlib.sha256(binary.read_bytes()).digest() == digest
            after = shell.command("stats lib")
            assert re.search(rb"artifact_requests=(\d+)", before).group(1) == re.search(
                rb"artifact_requests=(\d+)", after).group(1), (before, after)
            import subprocess
            query = ('import ctypes,sys; lib=ctypes.CDLL(sys.argv[1]); '
                     'assert lib.answer()==7; assert hasattr(lib,"__crucible_library_tests_v1"); assert lib.test_only_mock()==7; '
                     'assert not any(hasattr(lib, "$crucible.test.outcome."+str(i)) for i in range(1,257))')
            ordinary = subprocess.run([sys.executable, "-c", query, str(binary)], capture_output=True, timeout=30)
            assert ordinary.returncode == 0 and b"PASS passes" not in ordinary.stdout, ordinary
            # test loads a private same-directory snapshot, not the public
            # library. Hold the child to verify the exact snapshot and that
            # the loaded public image can be replaced without affecting it.
            (root / "hold_check").touch()
            start = len(shell.output())
            shell.send("test lib")
            try:
                shell.wait_for(lambda data: b"SNAPSHOT_READY" in data, start)
                snapshots = list(binary.parent.glob(binary.name + ".check-*" + extension))
                assert len(snapshots) == 1, snapshots
                assert hashlib.sha256(snapshots[0].read_bytes()).digest() == digest
                replacement = binary.with_name(binary.name + ".replacement")
                replacement.write_bytes(binary.read_bytes())
                os.replace(replacement, binary)
            finally:
                (root / "release_check").touch()
            held = shell.wait_for(lambda data: b"[crucible] Test failed" in data, start)
            assert b"PASS captured_image" in held and b"Process exited with code 1" in held, held
            shell.command("stats lib")
            assert not list(binary.parent.glob(binary.name + ".check-*" + extension))
            (root / "hold_check").unlink()
            (root / "release_check").unlink()
            # A native process failure is confined to the child; the shell
            # remains usable and can build/run a repaired library afterwards.
            checks.write_text(good_checks + '\nextern "C" fn abort();\n#["test"] fn crashes() -> void { abort(); }\n')
            assert STATUS.findall(shell.complete("build", "lib"))[-1] == b"Build succeeded"
            crashed = shell.command("test lib")
            assert b"Process exited with code" in crashed and b"Process exited with code 0" not in crashed, crashed
            assert b"PASS crashes" not in crashed, crashed
            # Current diagnostics must not cause previously built tests to run.
            checks.write_text(good_checks + '\nfn incompatible( -> void {}\n')
            assert STATUS.findall(shell.complete("build", "lib"))[-1] == b"Build failed"
            error_offset = len(shell.error())
            stale = shell.command("test lib")
            assert b"PASS passes" not in stale and b"Process exited with code" not in stale, stale
            assert b"Tests not run" in stale or b"target preparation failed" in stale or b"shared test artifact is not ready" in shell.error()[error_offset:]
            stale_check = shell.command("test lib")
            assert b"Build failed" in stale_check and b"Tests not run" in stale_check, stale_check
            assert b"PASS passes" not in stale_check and b"Process exited with code" not in stale_check, stale_check
            checks.write_text(good_checks)
            shell.command("profile optimized_checks")
            assert STATUS.findall(shell.complete("build", "lib"))[-1] == b"Build succeeded"
            checked = shell.command("test lib")
            assert b"PASS passes" in checked and b"FAIL fails" in checked and b"Process exited with code 1" in checked, checked
            # Even a manually provided target marker cannot enable test sources
            # in a disabled profile; the missing module is never registered.
            checks.unlink()
            shell.command("profile release")
            assert STATUS.findall(shell.complete("build", "lib"))[-1] == b"Build succeeded"
            disabled = shell.command("test lib")
            assert b"Process exited with code" not in disabled, disabled
            release = root / ".build" / "release" / ("lib" + extension)
            # Inspect in a separate process so the test itself does not pin a
            # Windows DLL and interfere with cleanup of the work directory.
            import subprocess
            query = ('import ctypes,sys; lib=ctypes.CDLL(sys.argv[1]); '
                     'assert lib.answer()==7; assert not hasattr(lib,"__crucible_library_tests_v1"); assert not hasattr(lib,"test_only_mock")')
            assert subprocess.run([sys.executable, "-c", query, str(release)], timeout=30).returncode == 0
            assert shell.finish().returncode == 0

# A source-only imported contract must not inherit the consumer's tool-owned
# test marker. This deliberately leaves its private test source nonexistent.
if native:
    with tempfile.TemporaryDirectory(prefix="crucible-test-marker-import-") as directory:
        root = pathlib.Path(directory)
        (root / "cinnabar.yaml").write_text(
            'version: "2026.12"\nprofiles:\n  debug:\n    optimization: O0\n    tests: true\n'
            'targets:\n  app:\n    type: executable\n    entry: app.cb\n'
            '  dependency:\n    type: library-interface\n    entry: dependency.cb\n'
        )
        (root / "dependency.cb").write_text(
            'module dependency { export fn answer() -> i32 { return 7; } }\n'
            'meta if (concept { typename std::build::Tests; }) { include "missing_test_source.cb"; }\n'
        )
        (root / "app.cb").write_text(
            'include <dependency>; import <dependency>;\n'
            'class test_failure {}\n'
            '#["test"] fn passes() -> void ! test_failure { if (answer() != 7) { raise test_failure(); } }\n'
            'fn main(i32 argc, char** argv) -> i32 { return answer(); }\n'
        )
        with Shell([str(exe)], root, 30) as shell:
            checked = shell.command("test app")
            assert b"PASS passes" in checked and b"Process exited with code 0" in checked, checked
            assert b"[crucible] Test passed" in checked, checked
            assert shell.finish().returncode == 0

# An external CBI can require a local target that the interactive background
# graph has not discovered yet. test must use the current local source,
# never a stale external artifact of the same library name.
if native:
    import json
    import subprocess
    with tempfile.TemporaryDirectory(prefix="crucible-check-transitive-cbi-") as directory:
        root = pathlib.Path(directory)
        producer, consumer = root / "producer", root / "consumer"
        producer.mkdir()
        consumer.mkdir()
        (producer / "base.cb").write_text('module base { include "base_api.cb"; import "base_api.cb"; }')
        base_api = producer / "base_api.cb"
        base_api.write_text('export fn base_value() -> i32 { return 6; }')
        (producer / "wrapper.cb").write_text(
            'include <base>; module wrapper { include "wrapper_api.cb"; import "wrapper_api.cb"; }')
        (producer / "wrapper_api.cb").write_text(
            'import <base>; export fn wrapped() -> i32 { return base_value() + 1; }')
        (producer / "cinnabar.yaml").write_text(
            'version: "2026.12"\ntargets:\n  wrapper:\n    type: static\n    entry: wrapper.cb\n'
            '  base:\n    type: static\n    entry: base.cb\n')
        produced = subprocess.run([str(exe), "--batch", "build", str(producer / "cinnabar.yaml"), "wrapper"],
                                  cwd=producer, capture_output=True, timeout=30)
        assert produced.returncode == 0, (produced.stdout, produced.stderr)
        external = producer / ".build" / "debug"
        assert (external / "wrapper.cbi").is_file() and (external / "base.cbi").is_file()
        (consumer / "app.cb").write_text(
            'include <wrapper>; import <wrapper>; class test_failure {}\n'
            '#["test"] fn passes() -> void ! test_failure { if (wrapped() != 7) { raise test_failure(); } }\n'
            'fn main(i32 argc, char** argv) -> i32 { return 0; }\n')
        (consumer / "cinnabar.yaml").write_text(
            'version: "2026.12"\nprofiles:\n  debug:\n    optimization: O0\n    tests: true\n'
            'targets:\n  app:\n    type: executable\n    entry: app.cb\n    library-paths:\n      - ' +
            json.dumps(external.as_posix()) + '\n  base:\n    type: static\n    entry: ' +
            json.dumps((producer / "base.cb").as_posix()) + '\n')
        with Shell([str(exe)], consumer, 30) as shell:
            first = shell.command("test app")
            assert b"PASS passes" in first and b"Process exited with code 0" in first, first
            assert (consumer / ".build" / "debug" / "base.cbi").is_file()
            base_api.write_text('export fn base_value() -> i32 { return true; }')
            error_offset = len(shell.error())
            rejected = shell.command("test app")
            assert b"dependency build failed: base" in shell.error()[error_offset:], rejected
            assert b"CAT1006" in rejected and b"Tests not run" in rejected, rejected
            assert b"PASS passes" not in rejected and b"Process exited with code" not in rejected, rejected
            assert not (consumer / ".build" / "debug" / "base.cbi").exists()
            assert (external / "base.cbi").is_file()
            assert shell.finish().returncode == 0

# A clean editor startup must not emit artifacts, even with a native local
# dependency. Explicit build (including the await-build protocol) prepares
# that dependency; subsequent background failures preserve public outputs.
if native:
    with tempfile.TemporaryDirectory(prefix="crucible-editor-startup-") as directory:
        root = pathlib.Path(directory)
        manifest = root / "cinnabar.yaml"
        manifest.write_text(
            'version: "2026.12"\ndefault_target: app\ntargets:\n'
            '  app:\n    type: executable\n    entry: app.cb\n'
            '  support:\n    type: static\n    entry: support.cb\n'
        )
        app = root / "app.cb"
        support = root / "support.cb"
        app_text = 'include <support>; import <support>; fn main(i32 argc, char** argv) -> i32 { return value(); }'
        support_text = 'module support { export fn value() -> i32 { return 7; } }'
        app.write_text(app_text)
        support.write_text(support_text)
        product = root / ".build" / "debug"
        executable = product / ("app.exe" if sys.platform == "win32" else "app")
        interface = product / "support.cbi"
        with Shell([str(exe), "--editor", str(manifest)], root, 30) as shell:
            # There is no native CBI on a fresh checkout. A semantic check
            # may report a missing interface; that is not permission to build.
            shell.wait_for(lambda data: b"[support] Check succeeded" in data and
                           (b"[app] Check succeeded" in data or b"[app] Build failed" in data))
            assert not executable.exists() and not interface.exists()
            assert b"artifact_requests=0" in shell.command("stats app")
            assert b"artifact_requests=0" in shell.command("stats support")
            success(shell, "build")
            assert executable.is_file() and interface.is_file()
            run = shell.command("run --inline app")
            assert b"Process exited with code 7" in run, run
            assert shell.finish().returncode == 0

        before_executable = (executable.read_bytes(), executable.stat().st_mtime_ns)
        before_interface = (interface.read_bytes(), interface.stat().st_mtime_ns)
        support.write_text('module support { export fn value() -> i32 { return +; } }')
        with Shell([str(exe), "--editor", str(manifest)], root, 30) as shell:
            shell.wait_for(lambda data: b"[support] Build failed" in data and
                           (b"[app] Check succeeded" in data or b"[app] Build failed" in data))
            assert (executable.read_bytes(), executable.stat().st_mtime_ns) == before_executable
            assert (interface.read_bytes(), interface.stat().st_mtime_ns) == before_interface
            start = len(shell.output())
            app.write_text(bad)
            shell.wait_for(lambda data: b"[app] Build failed" in data, start)
            assert (executable.read_bytes(), executable.stat().st_mtime_ns) == before_executable
            assert (interface.read_bytes(), interface.stat().st_mtime_ns) == before_interface
            assert b"artifact_requests=0" in shell.command("stats app")
            assert b"artifact_requests=0" in shell.command("stats support")
            assert shell.finish().returncode == 0
        print("PASS editor startup, linked explicit build, and edits preserve artifacts")
