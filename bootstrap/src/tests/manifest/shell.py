"""Interactive frontend integration; no daemon socket required.
Run: python shell.py /path/to/Crucible [--native]
"""
import os
import pathlib
import subprocess
import shutil
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell, STATUS, run_shell
from process_runner import Process, exit_description, run_process

exe = pathlib.Path(sys.argv[1]).resolve()
c_frontend = "cl" if os.name == "nt" else "cc"
cpp_frontend = "cl" if os.name == "nt" else "c++"
with tempfile.TemporaryDirectory(prefix="crucible-shell-test-") as directory:
    root = pathlib.Path(directory)
    source = pathlib.Path(__file__).parent
    for name in ("cinnabar.yaml", "main.cb"):
        (root / name).write_bytes((source / name).read_bytes())
    env = os.environ.copy()
    env.update(TMPDIR=str(root), TEMP=str(root), TMP=str(root))
    # Wait for the workspace's own startup pass before any explicit
    # requests: both the selected executable and its nonselected IR target
    # are usable and should settle without Build.
    native = "--native" in sys.argv[2:]
    completion = "Build succeeded" if native or "--marker" in sys.argv[2:] else "Check succeeded"
    with Shell([str(exe), str(root / "cinnabar.yaml")], cwd=root, env=env, timeout=30) as shell:
        shell.wait_for(lambda data: all(f"[{name}] {completion}".encode() in data for name in ("app", "app-ir")))
        listed = shell.command("list")
        assert b"app-ir  llvm-ir" in listed, listed
        assert b"app  executable" in shell.command("run list")
        assert STATUS.findall(shell.complete("check", "app"))[-1] == b"Check succeeded"
        assert STATUS.findall(shell.complete("check", "app-ir"))[-1] == b"Check succeeded"
        stats = shell.command("stats app")
        assert b"validation_count=1" in stats, stats
        if native:
            assert (root / ".build/debug/app-ir.ll").is_file()
            assert (root / ".build/debug" / ("app.exe" if os.name == "nt" else "app")).is_file()
            launched = shell.command("run --inline app")
            assert b"Process exited with code 0" in launched, launched
        result = shell.finish()
        assert result.returncode == 0, (result.stdout, result.stderr)
        assert b"Crucible" in result.stdout and b"Example 0.1.0" in result.stdout
        assert b"Crucible:" not in result.stderr, result.stderr
    print("PASS manifest shell: automatic startup, target listing, checking, cached status" +
          (", native products and launch-only Run" if native else ""))

    # Keep stdin open like a real interactive shell, then edit on disk.
    log = root / "shell.log"
    with log.open("w", encoding="utf-8") as output:
        process = Process([str(exe), str(root / "cinnabar.yaml")], stdin=subprocess.PIPE,
                                   stdout=output, stderr=output, env=env, text=True)
        def wait_for(needle, old_count=0):
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                text = log.read_text(encoding="utf-8", errors="replace")
                if text.count(needle) > old_count:
                    return text
                if process.poll() is not None:
                    raise AssertionError(f"shell exit: {exit_description(process.returncode)}\n{text}")
                time.sleep(.05)
            raise AssertionError("background diagnostic not observed: " + needle + "\n" + text)
        try:
            completion = "[app] Build succeeded" if "--native" in sys.argv[2:] or "--marker" in sys.argv[2:] else "[app] Check succeeded"
            checked = wait_for(completion)
            (root / "main.cb").write_text("fn main(i32 argc, char** argv) -> i32 { return 0 }")
            wait_for("[app] Build failed")
            (root / "main.cb").write_bytes((source / "main.cb").read_bytes())
            wait_for(completion, checked.count(completion))
            process.stdin.write("exit\n")
            process.stdin.flush()
            assert process.wait(timeout=10) == 0, (exit_description(process.returncode), log.read_text(errors="replace"))
        finally:
            failed = sys.exc_info()[0] is not None
            original_exit = process.poll()
            try:
                process.close_tree()
            finally:
                if failed:
                    print(f"shell exit: {exit_description(original_exit)}", file=sys.stderr)
                    print(log.read_text(encoding="utf-8", errors="replace"), file=sys.stderr)
                try:
                    process.stdin.close()
                except BrokenPipeError:
                    pass
        print("PASS manifest shell: automatic disk diagnostics and recovery")

# Only the manifest may be passed at startup, and omission uses cwd.
with tempfile.TemporaryDirectory(prefix="crucible-default-manifest-") as directory:
    root = pathlib.Path(directory)
    (root / "cinnabar.yaml").write_text('version: "12-2026"\ntargets:\n  app:\n    entry: main.cb\n')
    (root / "main.cb").write_text('fn main(i32 argc, char** argv) -> i32 { return 0; }')
    result = run_shell([str(exe)], cwd=root, input="list\nexit\n", capture_output=True, text=True, timeout=30)
    assert result.returncode == 0 and "app  executable" in result.stdout, result
    for args in (["main.cb"], ["--emit", "llvm-ir"], ["daemon", "start"], ["cinnabar.yaml", "--stats"]):
        result = run_process([str(exe), *args], cwd=root, capture_output=True, text=True, timeout=10)
        assert result.returncode == 2 and "Usage:" in result.stderr, result
    print("PASS manifest-only startup and cwd default")

with tempfile.TemporaryDirectory(prefix="crucible-explicit-native-") as directory:
    root = pathlib.Path(directory)
    for name, contents in {
        "native/lib/zlib.lib": "native placeholder",
        "native/bin/zlib1.dll": "runtime placeholder",
        "binding.cb": 'module compression { include "api.cb"; import "api.cb"; }',
        "api.cb": 'export extern "C" fn compressBound(u32 length) -> u32;',
        "main.cb": 'include <zlib>; import <compression>; fn main(i32 argc, char** argv) -> i32 { return (i32)compressBound(1); }',
        "cinnabar.yaml": 'version: "12-2026"\ndefault_target: zlib\ntargets:\n  app:\n    type: object\n    entry: main.cb\n  zlib:\n    type: library-interface\n    entry: binding.cb\n    native-library: native/lib/zlib.lib\n    runtime-library: native/bin/zlib1.dll\n',
    }.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents)
    # The fixture contains marker bytes, not real native libraries. The
    # automatic consumer is an object target, so it may validate/import the
    # binding without trying to link placeholder native bytes.
    result = run_shell([str(exe)], cwd=root, input="build zlib\ncheck app\nexit\n", capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result
    assert (root / ".build/debug/zlib.cbi").is_file(), result
    assert "Build succeeded" in result.stdout and "error" not in result.stdout.lower(), result
    print("PASS explicit native interface generation and application semantic check")

with tempfile.TemporaryDirectory(prefix="crucible-profiles-") as directory:
    root = pathlib.Path(directory)
    (root / "dependencies").mkdir()
    (root / "dependencies/api.cb").write_text('export fn value() -> i32 { return 0; }')
    (root / "main.cb").write_text('include "api.cb"; import "api.cb"; fn main(i32 argc, char** argv) -> i32 { return value(); }')
    (root / "cinnabar.yaml").write_text('version: "2026.12"\ndefaults:\n  profile: debug\nprofiles:\n  debug:\n    optimization: O0\n  release:\n    optimization: O2\nproviders: []\ntargets:\n  app:\n    entry: main.cb\n    source-paths:\n      - dependencies\n')
    commands = "check app\nprofile release\ncheck app\nprofile list\n"
    if "--native" in sys.argv[2:]:
        commands += "build app\nprofile debug\nbuild app\n"
    result = run_shell([str(exe)],cwd=root,input=commands+"exit\n",capture_output=True,text=True,timeout=30)
    assert result.returncode == 0 and result.stdout.count("Check succeeded") >= 2, result
    assert "release O2 [active]" in result.stdout, result
    if "--native" in sys.argv[2:]:
        for profile in ("debug","release"):
            assert (root / ".build" / profile / ("app.exe" if os.name == "nt" else "app")).is_file()
    print("PASS source search directory and live profile switch")

with tempfile.TemporaryDirectory(prefix="crucible-provider-platform-") as directory:
    root = pathlib.Path(directory)
    (root / "libraries/math").mkdir(parents=True)
    (root / "libraries/math/main.cb").write_text('module mathematics { include "api.cb"; import "api.cb"; }')
    (root / "libraries/math/api.cb").write_text('export fn answer() -> i32 { return 7; }')
    (root / "main.cb").write_text('include <math>; import <mathematics>; fn main(i32 argc, char** argv) -> i32 { return answer(); }')
    (root / "cinnabar.yaml").write_text('version: "2026.12"\noutput-directory: output\nplatforms:\n  host:\n    triple: host\n  alternate:\n    triple: host\n  incompatible:\n    triple: not-a-native-triple\nproviders:\n  - type: directory\n    path: libraries\ntargets:\n  app:\n    entry: main.cb\n')
    commands="check app\nplatform incompatible\nplatform alternate\ncheck app\nplatform list\n"
    if "--native" in sys.argv[2:]: commands+="build app\n"
    result=run_shell([str(exe)],cwd=root,input=commands+"exit\n",capture_output=True,text=True,timeout=30)
    assert result.returncode==0 and result.stdout.count("Check succeeded")>=2,result
    assert "unsupported platform triple" in result.stderr and "alternate host [active]" in result.stdout,result
    if "--native" in sys.argv[2:]:
        assert (root/"output"/"debug"/"alternate"/("app.exe" if os.name=="nt" else "app")).is_file(), result
    print("PASS directory provider, source library, platform switching, custom output root")

with tempfile.TemporaryDirectory(prefix="crucible-extension-dispatch-") as directory:
    root = pathlib.Path(directory)
    (root / "main.cb").write_text('include "helper.cc"; extern "C" fn answer() -> i32; fn main(i32 argc, char** argv) -> i32 { return answer(); }')
    (root / "helper.cc").write_text('extern "C" int answer() { return 7; }')
    (root / "cinnabar.yaml").write_text(f'version: "2026.12"\nfrontends:\n  .cc: {cpp_frontend}\ntargets:\n  app:\n    entry: main.cb\n')
    result = run_shell([str(exe)],cwd=root,input="check app\nexit\n",capture_output=True,text=True,timeout=30)
    assert result.returncode==0 and "Check succeeded" in result.stdout, result
    print("PASS extension mapping for a non-C foreign translation unit")

with tempfile.TemporaryDirectory(prefix="crucible-native-sources-") as directory:
    root = pathlib.Path(directory)
    (root / "native").mkdir()
    (root / "main.cb").write_text('extern "C" fn answer() -> i32; fn main(i32 argc, char** argv) -> i32 { return answer(); }')
    (root / "native/answer.cpp").write_text('extern "C" int answer() { return 7; }')
    (root / "native/extra.c").write_text('int extra(void) { return 0; }')
    (root / "native/config.h").write_text('#define ANSWER 7')
    (root / "cinnabar.yaml").write_text(f'version: "2026.12"\nfrontends:\n  .c: {c_frontend}\n  .cpp: {cpp_frontend}\ntargets:\n  app:\n    entry: main.cb\n    sources:\n      - native\n    include-paths:\n      - native\n')
    result = run_shell([str(exe)],cwd=root,input="check app\nexit\n",capture_output=True,text=True,timeout=30)
    assert result.returncode==0 and "Check succeeded" in result.stdout, result
    print("PASS mixed C/C++ target sources without Cinnabar source inclusion")

# Marker emitter or native backend required for actual library publication.
if "--native" in sys.argv[2:] or "--marker" in sys.argv[2:]:
    with tempfile.TemporaryDirectory(prefix="crucible-build-graph-") as directory:
        root=pathlib.Path(directory)
        for name, contents in {
            "zzz.cb": 'module zzz { include "zzz_api.cb"; import "zzz_api.cb"; }',
            "zzz_api.cb": 'export fn baseValue() -> i32 { return 7; }',
            "aaa.cb": 'include <zzz>; module aaa { include "aaa_api.cb"; import "aaa_api.cb"; }',
            "aaa_api.cb": 'import <zzz>; export fn value() -> i32 { return baseValue(); }',
            "main.cb": 'include <aaa>; import <aaa>; fn main(i32 argc, char** argv) -> i32 { return value(); }',
            "cinnabar.yaml": 'version: "2026.12"\ndefault_target: app\ntargets:\n  aaa:\n    type: static\n    entry: aaa.cb\n  zzz:\n    type: static\n    entry: zzz.cb\n  app:\n    entry: main.cb\n',
        }.items():(root/name).write_text(contents)
        with Shell([str(exe)], cwd=root, timeout=30) as shell:
            # Native publication here is the background build graph's job;
            # the explicit source check itself must not publish the libraries.
            report = shell.wait_for(lambda data: b"[zzz] Build succeeded" in data and b"[aaa] Build succeeded" in data)
            assert report.index(b"[zzz] Build succeeded") < report.index(b"[aaa] Build succeeded"), report
            for library in ("aaa", "zzz"):
                assert (root / ".build/debug" / (library + ".cbi")).is_file(), report
            assert STATUS.findall(shell.complete("check", "app"))[-1] == b"Check succeeded"
            assert shell.finish().returncode == 0
        print("PASS library graph schedules dependencies before consumers, independent of target name")

# Generated interfaces can describe linked typed global storage, not merely
# callable functions. The consumer must see exactly the producer's object.
if "--native" in sys.argv[2:]:
    with tempfile.TemporaryDirectory(prefix="crucible-cbi-storage-") as directory:
        root = pathlib.Path(directory)
        (root / "cinnabar.yaml").write_text(
            'version: "2026.12"\ndefault_target: app\ntargets:\n'
            '  shader:\n    type: static\n    entry: shader.cb\n'
            '  app:\n    type: executable\n    entry: main.cb\n'
        )
        (root / "shader.cb").write_text(
            'module Shader { export const u08[3] bytes(1,2,3); '
            'export fn address() -> u08* { return &bytes[0]; } }'
        )
        (root / "main.cb").write_text(
            'include <shader>; import <Shader>; '
            'fn main(i32 argc, char** argv) -> i32 { '
            'if (bytes[0] != 1 || bytes[1] != 2 || bytes[2] != 3) { return 1; } '
            'if (&bytes[0] != address()) { return 2; } return 0; }'
        )
        result = run_shell([str(exe)], cwd=root, input="build app\nrun --inline app\nexit\n",
                           capture_output=True, text=True, timeout=30)
        assert result.returncode == 0 and "Process exited with code 0" in result.stdout, result
        cbi = root / ".build" / "debug" / "shader.cbi"
        assert cbi.read_bytes().splitlines()[0] == b"CINNABAR-CBI-8"
        print("PASS CBI exposes one producer-owned typed immutable byte array")

# A real non-Cinnabar file generator supplies semantic declarations and a
# native immutable payload. The same resident shell must invalidate the build
# when its captured input changes, and the final executable needs no sidecar.
if "--native" in sys.argv[2:]:
    with tempfile.TemporaryDirectory(prefix="crucible-generated-interface-") as directory:
        root = pathlib.Path(directory)
        generator_source = root / "generator.c"
        generator_source.write_bytes((pathlib.Path(__file__).parent / "generator_object.c").read_bytes())
        generator = root / ("fixture-generator.exe" if os.name == "nt" else "fixture-generator")
        if os.name == "nt":
            command = [c_frontend, "/nologo", "/TC", str(generator_source),
                       "/Fo" + str(root / "fixture-generator.obj"), "/Fe" + str(generator)]
        else:
            command = [c_frontend, str(generator_source), "-o", str(generator)]
        compiled = run_process(command, cwd=root, capture_output=True, timeout=30)
        assert compiled.returncode == 0 and generator.is_file(), compiled

        source = root / "payload.blob"
        source.write_text("7")
        (root / "cinnabar.yaml").write_text(
            'version: "2026.12"\ndefault_target: app\n'
            f'interface-generators:\n  .blob: "{generator.as_posix()}"\n'
            'targets:\n  app:\n    type: executable\n    entry: main.cb\n'
        )
        main = root / "main.cb"
        body = ('fn main(i32 argc, char** argv) -> i32 { '
                'if (bytes[1] != 0 || bytes[2] != 255) { return 99; } return (i32)bytes[0]; }')
        valid = 'include "payload.blob"; import "payload.blob"; ' + body
        main.write_text(valid)
        executable = root / ".build" / "debug" / ("app.exe" if os.name == "nt" else "app")
        with Shell([str(exe)], cwd=root, timeout=60) as shell:
            shell.wait_for(lambda data: b"[app] Build succeeded" in data)
            assert executable.is_file()
            original = executable.read_bytes(), executable.stat().st_mtime_ns
            checked = shell.complete("check", "app")
            assert STATUS.findall(checked)[-1] == b"Check succeeded", checked
            # Check does not replace the automatically published executable.
            assert (executable.read_bytes(), executable.stat().st_mtime_ns) == original
            # Copy only the native executable: no .blob, .cbi or native object.
            standalone = root / "standalone"
            standalone.mkdir()
            copied = standalone / executable.name
            shutil.copy2(executable, copied)
            assert run_process([str(copied)], cwd=standalone, timeout=10).returncode == 7

            source.write_text("9")
            rebuilt = shell.complete("build", "app")
            assert STATUS.findall(rebuilt)[-1] == b"Build succeeded", rebuilt
            assert run_process([str(executable)], cwd=standalone, timeout=10).returncode == 9

            # Changing the configured executable itself invalidates the
            # resident input snapshot, even when the external source is unchanged.
            generator_source.write_text(generator_source.read_text().replace(
                "identity, value);", "identity, value + 1);"))
            updated_generator = run_process(command, cwd=root, capture_output=True, timeout=30)
            assert updated_generator.returncode == 0, updated_generator
            regenerated = shell.complete("build", "app")
            assert STATUS.findall(regenerated)[-1] == b"Build succeeded", regenerated
            assert run_process([str(executable)], cwd=standalone, timeout=10).returncode == 10

            main.write_text('include "payload.blob"; ' + body)
            hidden = shell.complete("check", "app")
            assert STATUS.findall(hidden)[-1] == b"Check failed", hidden
            main.write_text('import "payload.blob"; ' + body)
            unlinked = shell.complete("check", "app")
            assert STATUS.findall(unlinked)[-1] == b"Check failed", unlinked
            assert b"corresponding include" in unlinked, unlinked
            # Each generated interface owns distinct native data despite
            # publishing the same friendly name. Read through independent
            # lexical imports and verify both values and exact address identity.
            source.write_text("7")
            for name, value in (("second", 11), ("third", 19)):
                (root / f"{name}.blob").write_text(str(value))
            for name, blob in (("first", "payload"), ("second", "second"), ("third", "third")):
                (root / f"{name}.cb").write_text(
                    f'include "{blob}.blob"; import "{blob}.blob"; '
                    f'export fn {name}() -> u08* {{ return &bytes[0]; }}')
            main.write_text(
                'include "first.cb"; import "first.cb"; '
                'include "second.cb"; import "second.cb"; '
                'include "third.cb"; import "third.cb"; '
                'fn main(i32 argc, char** argv) -> i32 { '
                'if (first() == second() || first() == third() || second() == third()) { return 91; } '
                'if (first() != first() || second() != second() || third() != third()) { return 92; } '
                'if (first()[0] != 8 || second()[0] != 12 || third()[0] != 20) { return 93; } '
                'return 0; }')
            separate = shell.complete("build", "app")
            assert STATUS.findall(separate)[-1] == b"Build succeeded", separate
            assert run_process([str(executable)], cwd=standalone, timeout=10).returncode == 0

            main.write_text(
                'include "payload.blob"; import "payload.blob"; '
                'include "second.blob"; import "second.blob"; ' + body)
            ambiguous = shell.complete("check", "app")
            assert STATUS.findall(ambiguous)[-1] == b"Check failed", ambiguous
            assert b"ambiguous global variable" in ambiguous, ambiguous

            main.write_text(valid)
            source.write_text("invalid")
            rejected = shell.complete("check", "app")
            assert STATUS.findall(rejected)[-1] == b"Check failed", rejected
        # Combine the generated archive with a genuine framework-owned CRT
        # entry. The entry scan must use the generated snapshot, not register
        # its temporary archive as a persistent file input (which is removed
        # before coordinator validation and would rebuild forever).
        manifest = root / "cinnabar.yaml"
        manifest.write_text(manifest.read_text().replace(
            "    entry: main.cb\n", "    entry: main.cb\n    link-targets:\n      - startup\n") +
            "  startup:\n    type: static\n    entry: startup.cb\n")
        (root / "startup.cb").write_text(
            'extern "C" fn app_entry(i32 argc, char** argv) -> i32; '
            'fn invoke(i32 argc, char** argv) -> i32 { return app_entry(argc, argv); } '
            'fn main(i32 argc, char** argv) -> i32 { return invoke(argc, argv); }')
        source.write_text("13")
        main.write_text('include "payload.blob"; import "payload.blob"; ' +
            body.replace("fn main(", 'extern "C" fn app_entry('))
        with Shell([str(exe)], cwd=root, timeout=60) as shell:
            built = shell.complete("build", "app")
            assert STATUS.findall(built)[-1] == b"Build succeeded", built
            shutil.copy2(executable, copied)
            assert run_process([str(copied)], cwd=standalone, timeout=10).returncode == 14
            import re
            before = shell.command("stats app")
            again = shell.complete("build", "app")
            after = shell.command("stats app")
            assert STATUS.findall(again)[-1] == b"Build succeeded", again
            assert re.search(rb"artifact_requests=(\d+)", before).group(1) == re.search(
                rb"artifact_requests=(\d+)", after).group(1), (before, after)
        print("PASS generated interface with framework-owned native entry and stable captured snapshot")
        print("PASS generated CBI symbols, embedded payload, explicit build, linkage and input invalidation")

with tempfile.TemporaryDirectory(prefix="crucible-nested-manifest-") as directory:
    root = pathlib.Path(directory)
    fixtures = {
        "cinnabar.yaml": 'version: "2026.12"\noutput-directory: output\nsubfolders:\n  - examples\n  - tests\ntargets:\n  support:\n    type: static\n    entry: support.cb\n',
        "support.cb": 'fn support() -> i32 { return 0; }',
        "examples/cinnabar.yaml": 'extends: ../cinnabar.yaml\ndefault_target: triangle\nsubfolders:\n  - deeper\ntargets:\n  triangle:\n    entry: main.cb\n    link-targets:\n      - support\n',
        "examples/main.cb": 'fn main(i32 argc, char** argv) -> i32 { return 0; }',
        "examples/deeper/cinnabar.yaml": 'extends: ../cinnabar.yaml\ntargets:\n  triangle:\n    entry: main.cb\n',
        "examples/deeper/main.cb": 'fn main(i32 argc, char** argv) -> i32 { return 0; }',
        "tests/cinnabar.yaml": 'extends: ../cinnabar.yaml\ntargets:\n  triangle:\n    entry: main.cb\n',
        "tests/main.cb": 'fn main(i32 argc, char** argv) -> i32 { return 0; }',
    }
    for name, contents in fixtures.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents)

    def open_manifest(path, commands="list\nexit\n"):
        return run_shell([str(exe), str(path)], cwd=root, input=commands,
                              capture_output=True, text=True, timeout=30)

    result = open_manifest(root / "cinnabar.yaml")
    assert result.returncode == 0, result
    assert "examples::triangle  executable" in result.stdout, result
    assert "examples::deeper::triangle  executable" in result.stdout, result
    assert "tests::triangle  executable" in result.stdout, result
    commands = "list\ncheck examples::triangle\n"
    if "--native" in sys.argv[2:]:
        commands += "build examples::triangle\n"
    result = open_manifest(root / "examples/cinnabar.yaml", commands + "exit\n")
    assert result.returncode == 0, result
    assert "support  static" in result.stdout, result
    assert "examples::triangle  executable" in result.stdout and "[default]" in result.stdout, result
    assert "examples::deeper::triangle  executable" in result.stdout, result
    assert "tests::triangle" not in result.stdout, result
    assert "Check succeeded" in result.stdout, result
    result = open_manifest(root / "examples/deeper/cinnabar.yaml")
    assert result.returncode == 0 and "examples::deeper::triangle  executable" in result.stdout, result
    assert "support  static" in result.stdout and "tests::triangle" not in result.stdout, result
    (root / "examples/cinnabar.yaml").write_text("extends: ../tests/cinnabar.yaml\n")
    rejected = run_process([str(exe), str(root / "cinnabar.yaml")], cwd=root, input="exit\n",
                           capture_output=True, text=True, timeout=30)
    assert rejected.returncode == 2 and "Crucible manifest:" in rejected.stderr, rejected
    print("PASS nested manifests: scoped target identities, inherited settings, direct opening, inconsistent parent rejection")

# Object publication uses the selected target's format and extension; the
# native linker is deliberately unavailable for cross targets.
if "--native" in sys.argv[2:]:
    import platform
    if platform.machine().lower() in ("x86_64", "amd64") and (os.name == "nt" or sys.platform.startswith("linux")):
        with tempfile.TemporaryDirectory(prefix="crucible-cross-object-") as directory:
            root = pathlib.Path(directory)
            (root / "cinnabar.yaml").write_text(
                'version: "2026.12"\ndefault_target: unit\n'
                'platforms:\n  host:\n    triple: host\n    inherit-target-types: true\n'
                '  windows:\n    triple: x86_64-pc-windows-msvc\n    types:\n      - std::platform::Windows\n'
                '  linux:\n    triple: x86_64-unknown-linux-gnu\n    types:\n      - std::platform::Linux\n'
                'targets:\n  unit:\n    type: object\n    entry: unit.cb\n'
            )
            (root / "unit.cb").write_text(
                'meta if (concept { typename std::platform::Windows; }) { extern "C" fn target_probe() -> i32 { return 11; } } '
                'else if (concept { typename std::platform::Linux; }) { extern "C" fn target_probe() -> i32 { return 22; } }'
            )
            result = run_shell([str(exe)], cwd=root, input="platform windows\nbuild unit\nplatform linux\nbuild unit\nexit\n",
                               capture_output=True, text=True, timeout=30)
            coff = (root / ".build/debug/windows/unit.obj").read_bytes()
            elf = (root / ".build/debug/linux/unit.o").read_bytes()
            assert coff[:2] == b"\x64\x86", coff[:16]
            assert elf[:6] == b"\x7fELF\x02\x01" and elf[18:20] == b"\x3e\x00", elf[:20]
            print("PASS cross object publication: x86-64 COFF and ELF")
