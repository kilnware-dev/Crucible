"""One-shot manifest compilation, including native prerequisite isolation."""
import json
import os
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "tests"))
from process_runner import run_process

compiler = Path(sys.argv[1]).resolve()

def path_text(path):
    return json.dumps(path.resolve().as_posix(), ensure_ascii=False)

def batch(root, operation, target, status):
    result = run_process([str(compiler), "--batch", operation, str(root / "cinnabar.yaml"), target],
                         cwd=root, timeout=30)
    assert result.returncode == status, (result.args, result.returncode, result.stdout, result.stderr)
    assert b"LSP endpoint:" not in result.stdout and b"crucible> " not in result.stdout, result.stdout
    return result

def output(root, name):
    return root / ".build/debug" / (name + (".exe" if os.name == "nt" else ""))

def manifest(root, targets):
    (root / "cinnabar.yaml").write_text('version: "2026.12"\ntargets:\n' + targets, encoding="utf-8")

with tempfile.TemporaryDirectory(prefix="crucible-batch-") as directory:
    root = Path(directory) / "workspace ü"
    root.mkdir()
    manifest(root, '  app:\n    type: executable\n    entry: main.cb\n')
    entry = root / "main.cb"
    entry.write_text("fn main(i32 argc, char** argv) -> i32 { return 7; }", encoding="utf-8")
    assert b"Build succeeded" in batch(root, "check", "app", 0).stdout
    assert not output(root, "app").exists(), "batch check must not emit the selected executable"
    assert b"Build succeeded" in batch(root, "build", "app", 0).stdout
    assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 7
    output(root, "app").unlink()
    entry.write_text("fn main(i32 argc, char** argv) -> i32 { return true; }", encoding="utf-8")
    assert b"error CAT1006:" in batch(root, "check", "app", 1).stdout
    assert not output(root, "app").exists()
    assert b"unknown target" in batch(root, "check", "missing", 2).stderr
    batch(root, "run", "app", 2)
    (root / "cinnabar.yaml").write_text("not a manifest!", encoding="utf-8")
    batch(root, "build", "app", 2)
    print("PASS one-shot build, check, exact selected diagnostics, argument/manifest failure")

with tempfile.TemporaryDirectory(prefix="crucible-batch-deps-") as directory:
    root = Path(directory)
    (root / "base.cb").write_text('module base { include "base_api.cb"; import "base_api.cb"; }', encoding="utf-8")
    (root / "base_api.cb").write_text("export fn base_value() -> i32 { return 6; }", encoding="utf-8")
    (root / "wrapper.cb").write_text('include <base>; module wrapper { include "wrapper_api.cb"; import "wrapper_api.cb"; }', encoding="utf-8")
    (root / "wrapper_api.cb").write_text("import <base>; export fn wrapped() -> i32 { return base_value() + 1; }", encoding="utf-8")
    (root / "main.cb").write_text("include <wrapper>; import <wrapper>; fn main(i32 argc, char** argv) -> i32 { return wrapped(); }", encoding="utf-8")
    manifest(root, '  app:\n    type: executable\n    entry: main.cb\n'
                   '  wrapper:\n    type: static\n    entry: wrapper.cb\n'
                   '  base:\n    type: static\n    entry: base.cb\n')
    batch(root, "check", "app", 0)
    assert not output(root, "app").exists()
    assert (root / ".build/debug/base.cbi").is_file()
    assert (root / ".build/debug/wrapper.cbi").is_file()
    batch(root, "build", "app", 0)
    assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 7

    # A prebuilt external descriptor transitively needs a local project target.
    # The local target's current source/configuration, not an external copy of
    # its old artifact, must satisfy that prerequisite.
    consumer = root / "consumer"
    consumer.mkdir()
    manifest(consumer, '  app:\n    type: executable\n    entry: ' + path_text(root / "main.cb") +
                       '\n    library-paths:\n      - ' + path_text(root / ".build/debug") +
                       '\n  base:\n    type: static\n    entry: ' + path_text(root / "base.cb") + '\n')
    batch(consumer, "build", "app", 0)
    assert (consumer / ".build/debug/base.cbi").is_file()
    assert run_process([str(output(consumer, "app"))], cwd=consumer, timeout=30).returncode == 7

    # Change an actual prerequisite into a semantic failure. Even if its code
    # and message match the expected rejection, the selected check returns 2.
    (root / "base_api.cb").write_text("export fn base_value() -> i32 { return true; }", encoding="utf-8")
    result = batch(root, "check", "app", 2)
    assert b"dependency build failed: base" in result.stderr
    assert b"error CAT1006:" in result.stdout
    assert not (root / ".build/debug/base.cbi").exists()
    result = batch(consumer, "check", "app", 2)
    assert b"dependency build failed: base" in result.stderr
    assert b"error CAT1006:" in result.stdout
    print("PASS local native prerequisites, external CBI dependency, dependency failure isolation")

with tempfile.TemporaryDirectory(prefix="crucible-batch-contract-") as directory:
    root = Path(directory)
    fixture = Path(__file__).resolve().parents[4] / "tests/11_modules/imports/circular_library_contract"
    manifest(root, '  app:\n    type: executable\n    entry: ' + path_text(fixture / "main.cb") + '\n'
                   '  a:\n    type: static\n    entry: ' + path_text(fixture / "a.cb") + '\n'
                   '  b:\n    type: interface\n    entry: ' + path_text(fixture / "b.cb") + '\n')
    batch(root, "build", "app", 0)
    assert (root / ".build/debug/a.cbi").is_file()
    assert not (root / ".build/debug/b.cbi").exists(), "source-only contract is not an implicit CBI artifact"
    assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 0
    batch(root, "build", "b", 0)
    assert (root / ".build/debug/b.cbi").is_file(), "explicit requested interface build must emit CBI"
    print("PASS source-only contract cycle and explicitly requested interface build")

with tempfile.TemporaryDirectory(prefix="crucible-batch-invalid-contract-") as directory:
    root = Path(directory)
    (root / "contract.cb").write_text('module contract { include "api.cb"; import "api.cb"; }', encoding="utf-8")
    (root / "api.cb").write_text("export fn wrong() -> i32 { return true; }", encoding="utf-8")
    (root / "main.cb").write_text("include <contract>; import <contract>; fn main(i32 argc, char** argv) -> i32 { return 0; }", encoding="utf-8")
    manifest(root, '  app:\n    type: executable\n    entry: main.cb\n'
                   '  contract:\n    type: interface\n    entry: contract.cb\n')
    result = batch(root, "check", "app", 2)
    assert b"dependency check failed: contract" in result.stderr
    assert b"error CAT1006:" in result.stdout
    assert not (root / ".build/debug/contract.cbi").exists()
    print("PASS source-only dependency diagnostics remain distinct from selected diagnostics")

with tempfile.TemporaryDirectory(prefix="crucible-batch-frontend-") as directory:
    root = Path(directory)
    (root / "foreign.c").write_text("int answer(void) { return 7; }", encoding="utf-8")
    (root / "main.cb").write_text('include "foreign.c"; extern "C" fn answer() -> i32; fn main(i32 argc, char** argv) -> i32 { return answer(); }', encoding="utf-8")
    (root / "cinnabar.yaml").write_text('version: "2026.12"\nfrontends:\n  .c: ' +
        ('cl' if os.name == "nt" else 'cc') + '\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n', encoding="utf-8")
    result = batch(root, "build", "app", 1)
    assert b"external frontend not authorized" in result.stdout
    assert not output(root, "app").exists()
    print("PASS one-shot frontend trust remains disabled")

# Debug information is independent of optimization and opt-in per profile.
with tempfile.TemporaryDirectory(prefix="crucible-batch-debug-") as directory:
    import hashlib
    root = Path(directory)
    source = (
        'concept Absent { typename test_environment::NeverPresent; }\r\n'
        'meta if (!Absent) { include "helper.cb"; import "helper.cb"; } else { include "missing.cb"; }\r\n'
        'fn main(i32 argc, char** argv) -> i32 {\r\n'
        '    // Unicode: ä\r\n'
        '    i32 value = helper(argc);\r\n'
        '    return value;\r\n'
        '}\r\n'
    ).encode("utf-8")
    helper = b"export fn helper(i32 n) -> i32 {\n    return n + 4;\n}\n"
    (root / "main.cb").write_bytes(source)
    (root / "helper.cb").write_bytes(helper)
    targets = 'targets:\n  app:\n    type: executable\n    entry: main.cb\n  ir:\n    type: llvm-ir\n    entry: main.cb\n'
    for optimization in ("O0", "O2"):
        for setting in (True, False, None):
            profile = 'profiles:\n  debug:\n    optimization: ' + optimization + '\n'
            if setting is not None:
                profile += '    debug: ' + str(setting).lower() + '\n'
            (root / "cinnabar.yaml").write_text('version: "2026.12"\n' + profile + targets, encoding="utf-8")
            batch(root, "build", "ir", 0)
            ir = (root / ".build/debug/ir.ll").read_text(encoding="utf-8")
            assert ("DICompileUnit" in ir) == bool(setting), ir
            if setting:
                assert 'emissionKind: LineTablesOnly' in ir
                assert 'filename: "main.cb"' in ir and 'filename: "helper.cb"' in ir
                assert hashlib.md5(source).hexdigest() in ir and hashlib.md5(helper).hexdigest() in ir
                assert 'DILocation(line: 5,' in ir and 'DILocation(line: 2,' in ir, ir
            batch(root, "build", "app", 0)
            assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 5
            if os.name == "nt" and setting:
                assert (root / ".build/debug/app.exe.pdb").is_file()
    for setting in ("debug: maybe", "debug: true\n    debug: false"):
        (root / "cinnabar.yaml").write_text('version: "2026.12"\nprofiles:\n  debug:\n    optimization: O0\n    ' + setting + '\n' + targets, encoding="utf-8")
        result = batch(root, "build", "app", 2)
        assert b"Boolean debug" in result.stderr, result.stderr
    print("PASS opt-in line tables, captured raw checksums, CRLF/Unicode/meta offsets and unchanged execution")
