"""One-shot generated-object ABI/linkage regression. No .c frontend is configured."""
import json
import os
import pathlib
import shutil
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from process_runner import run_process
from shell_runner import Shell

compiler = pathlib.Path(sys.argv[1]).resolve()
fixture = pathlib.Path(__file__).with_name("generator_object.c")

def command(root, operation, status, target="app"):
    result = run_process([str(compiler), "--batch", operation, str(root / "cinnabar.yaml"), target],
                         cwd=root, capture_output=True, timeout=60)
    assert result.returncode == status, (result.args, result.returncode, result.stdout, result.stderr)
    return result

with tempfile.TemporaryDirectory(prefix="crucible-generated-object-") as temporary:
    root = pathlib.Path(temporary)
    generator = root / ("generator.exe" if os.name == "nt" else "generator")
    if os.name == "nt":
        build = ["cl", "/nologo", "/TC", str(fixture), "/Fo" + str(root / "generator.obj"), "/Fe" + str(generator)]
    else:
        build = ["cc", str(fixture), "-o", str(generator)]
    compiled = run_process(build, cwd=root, capture_output=True, timeout=30)
    assert compiled.returncode == 0 and generator.is_file(), (compiled.stdout, compiled.stderr)
    (root / "cinnabar.yaml").write_text(
        'version: "2026.12"\ndefault_target: app\ninterface-generators:\n  .blob: ' +
        json.dumps(generator.as_posix(), ensure_ascii=False) + '\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n', encoding="utf-8")
    main = root / "main.cb"
    main.write_text('include "payload.blob"; import "payload.blob"; '
                    'fn main(i32 argc, char** argv) -> i32 { '
                    'if (bytes[1] != 0 || bytes[2] != 255 || layout_value() != 19) { return 99; } '
                    'return (i32)bytes[0]; }', encoding="utf-8")
    payload = root / "payload.blob"
    payload.write_text("7")
    executable = root / ".build/debug" / ("app.exe" if os.name == "nt" else "app")
    cold = command(root, "check", 1)
    assert b"generated interface required; build the target first" in cold.stdout + cold.stderr
    assert not executable.exists()
    command(root, "build", 0)
    command(root, "check", 0)
    standalone = root / "standalone"
    standalone.mkdir()
    copied = standalone / executable.name
    shutil.copyfile(executable, copied)
    copied.chmod(executable.stat().st_mode)
    assert run_process([str(copied)], cwd=standalone, timeout=10).returncode == 7
    payload.write_text("9")
    command(root, "build", 0)
    shutil.copyfile(executable, copied)
    assert run_process([str(copied)], cwd=standalone, timeout=10).returncode == 9
    for value, expected in [(253, b"invalid generated native object"), (254, b"generated native object does not match target")]:
        payload.write_text(str(value))
        result = command(root, "build", 1)
        assert expected in result.stdout + result.stderr, (result.stdout, result.stderr)
    # The source contains no frontend, and declarations include an ordinary
    # Cinnabar function definition compiled beside the producer's object.
    print("PASS native generated object, linked declaration function, standalone binary, rebuild, malformed and wrong-target rejection")

    # A same-target shared test image consumes the generated archive privately.
    # Its public rich CBI can be loaded standalone without the generator.
    payload.write_text("9")
    manifest = root / "cinnabar.yaml"
    manifest.write_text(
        'version: "2026.12"\ninterface-generators:\n  .blob: ' +
        json.dumps(generator.as_posix(), ensure_ascii=False) +
        '\nprofiles:\n  debug:\n    optimization: O0\n    tests: true\n'
        'targets:\n  library:\n    type: shared\n    entry: library.cb\n', encoding="utf-8")
    library_source = root / "library.cb"
    library_source.write_text('include "checks.cb"; module public_api { class Marker {} '
                              'fn answer() -> i32 { return 7; } }', encoding="utf-8")
    (root / "private_wrapper.cb").write_text(
        'include "payload.blob"; import "payload.blob"; '
        'export fn actual() -> i32 { if (bytes[1] != 0 || bytes[2] != 255 || layout_value() != 19) { return 99; } '
        'return (i32)bytes[0]; } export fn first_layout() -> usize { return #sizeof(FixturePoint); }', encoding="utf-8")
    (root / "other.blob").write_text("7")
    (root / "private_other.cb").write_text(
        'include "other.blob"; import "other.blob"; '
        'export fn other_layout() -> usize { return #sizeof(FixturePoint); }', encoding="utf-8")
    (root / "checks.cb").write_text(
        'include "private_wrapper.cb"; import "private_wrapper.cb"; '
        'include "private_other.cb"; import "private_other.cb"; '
        'class test_failure {} #["test"] fn embedded() -> void ! test_failure { '
        'if (actual() != 9 || first_layout() != 9 || other_layout() != 7) { raise test_failure(); } }', encoding="utf-8")
    cold = command(root, "check", 1, "library")
    assert b"generated interface required; build the target first" in cold.stdout + cold.stderr
    command(root, "build", 0, "library")
    command(root, "check", 0, "library")
    with Shell([str(compiler), "--plain", "--no-lsp", str(manifest)], cwd=root, timeout=30) as shell:
        checked = shell.command("test library")
        assert b"PASS embedded" in checked and b"Test passed" in checked, checked
        result = shell.finish()
        assert result.returncode == 0 and b"LSP endpoint:" not in result.stdout, result
    published = root / ".build/debug"
    binary = published / ("library.dll" if os.name == "nt" else "library.so")
    descriptor = published / "library.cbi"
    assert binary.exists() and descriptor.exists()
    cbi = descriptor.read_bytes()
    assert b"generated_" not in cbi and b"private_wrapper.cb" not in cbi and b"payload.blob" not in cbi, cbi
    assert b"Marker" in cbi, "fixture must exercise the rich CBI path"
    assert not list(published.glob("generated_*"))
    standalone_library = standalone / binary.name
    shutil.copyfile(binary, standalone_library)
    child = [str(compiler), "--library-test-child", str(standalone_library)]
    if os.name != "nt":
        child.append(str(standalone))
    result = run_process(child, cwd=standalone, timeout=30, capture_output=True)
    assert result.returncode == 0 and b"PASS embedded" in result.stdout, (result.stdout, result.stderr)
    # The generated data symbol must not be a public DLL or ELF dynamic export.
    spelling = str(payload.resolve()).encode("utf-8")
    fingerprint = 14695981039346656037
    for byte in spelling:
        fingerprint = ((fingerprint ^ byte) * 1099511628211) & ((1 << 64) - 1)
    native_symbol = f"generated_{len(spelling)}_{fingerprint}_data"
    query = ('import ctypes,sys; lib=ctypes.CDLL(sys.argv[1]); '
             'assert not hasattr(lib, sys.argv[2])')
    result = run_process([sys.executable, "-c", query, str(standalone_library), native_symbol],
                         cwd=standalone, timeout=30, capture_output=True)
    assert result.returncode == 0, (result.stdout, result.stderr)
    consumer = root / "consumer"
    consumer.mkdir()
    for artifact in published.glob("library.*"):
        if artifact.suffix in (".dll", ".so", ".lib", ".cbi"):
            shutil.copyfile(artifact, consumer / artifact.name)
    (consumer / "cinnabar.yaml").write_text(
        'version: "2026.12"\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n'
        '    library-paths:\n      - .\n', encoding="utf-8")
    (consumer / "main.cb").write_text(
        'include <library>; import <public_api>; fn main(i32 argc, char** argv) -> i32 { return answer(); }',
        encoding="utf-8")
    command(consumer, "build", 0)
    consumer_exe = consumer / ".build/debug" / executable.name
    assert run_process([str(consumer_exe)], cwd=consumer, timeout=10).returncode == 7
    library_source.write_text('include "checks.cb"; module public_api { import "private_wrapper.cb"; }',
                              encoding="utf-8")
    result = command(root, "check", 1, "library")
    assert b"public modules cannot import private generated interfaces" in result.stdout + result.stderr
    print("PASS private shared generated archives, distinct imported class layouts, embedded native test, rich CBI standalone consumer, public leak rejection")

    # A single use site importing both distinct nominal types must not silently
    # choose one. Ordinary repeated class definitions within a target remain
    # an ODR error even across distinct named modules and without a reference.
    manifest.write_text(
        'version: "2026.12"\ninterface-generators:\n  .blob: ' +
        json.dumps(generator.as_posix(), ensure_ascii=False) +
        '\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n', encoding="utf-8")
    main.write_text('include "payload.blob"; import "payload.blob"; '
                    'include "other.blob"; import "other.blob"; '
                    'fn main(i32 argc, char** argv) -> i32 { return (i32)#sizeof(FixturePoint); }', encoding="utf-8")
    result = command(root, "build", 1)
    assert b"ambiguous type 'FixturePoint'" in result.stdout + result.stderr
    main.write_text('module first { class FixturePoint {} } module second { class FixturePoint {} } '
                    'fn main(i32 argc, char** argv) -> i32 { return 0; }', encoding="utf-8")
    result = command(root, "check", 1)
    assert b"multiple definitions of class 'FixturePoint'" in result.stdout + result.stderr
    print("PASS same-name imported type ambiguity and same-target ODR rejection")
