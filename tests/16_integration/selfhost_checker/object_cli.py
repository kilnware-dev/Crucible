"""Prove a real in-process LLVM provider and native object CLI."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
default = Path(sys.argv[2]).resolve()
fixtures = Path(__file__).resolve().parent / "fixtures"
environment = dict(os.environ)
environment.pop("LD_LIBRARY_PATH", None)


def invoke(binary, path, *args, cwd, **options):
    return subprocess.run([binary, *args, path], cwd=cwd, env=environment,
                          timeout=30, **options)


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    source = (fixtures / "llvm_native.cb").read_bytes()
    (root / "ordinary.cb").write_bytes(source)
    result = invoke(compiler, "ordinary.cb", "--emit-object", cwd=root, capture_output=True)
    assert result.returncode == 0 and not result.stderr and result.stdout.startswith(b"\x7fELF"), result
    repeated = invoke(compiler, "ordinary.cb", "--emit-object", cwd=root, capture_output=True)
    assert (repeated.returncode, repeated.stdout, repeated.stderr) == (0, result.stdout, b""), repeated
    (root / "ordinary.o").write_bytes(result.stdout)
    metadata = subprocess.check_output(["llvm-readobj", "--file-headers", "--symbols", "ordinary.o"], cwd=root)
    assert b"Relocatable" in metadata and b"Name: main " in metadata, metadata
    subprocess.run([os.environ.get("CC", "cc"), "ordinary.o", "-o", "ordinary"], cwd=root, check=True, timeout=30)
    for arguments, expected in (([], 42), (["argument"], 43)):
        actual = subprocess.run([root / "ordinary", *arguments], cwd=root, capture_output=True, timeout=10)
        assert (actual.returncode, actual.stdout, actual.stderr) == (expected, b"", b""), actual

    (root / "namespaces.cb").write_bytes((fixtures / "namespaces.cb").read_bytes())
    scoped = invoke(compiler, "namespaces.cb", "--emit-object", cwd=root, capture_output=True)
    assert scoped.returncode == 0 and not scoped.stderr and scoped.stdout.startswith(b"\x7fELF"), scoped
    (root / "namespaces.o").write_bytes(scoped.stdout)
    subprocess.run([os.environ.get("CC", "cc"), "namespaces.o", "-o", "namespaces"], cwd=root, check=True, timeout=30)
    outcome = subprocess.run([root / "namespaces"], cwd=root, capture_output=True, timeout=10)
    assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome

    disabled = invoke(default, "ordinary.cb", "--emit-object", cwd=root, capture_output=True)
    assert disabled.returncode == 3 and not disabled.stdout and b"provider is not configured" in disabled.stderr, disabled
    (root / "invalid.cb").write_bytes((fixtures / "type_mismatch.cb").read_bytes())
    for binary in (compiler, default):
        checked = invoke(binary, "invalid.cb", "--check", cwd=root, capture_output=True)
        invalid = invoke(binary, "invalid.cb", "--emit-object", cwd=root, capture_output=True)
        assert checked.returncode == 1 and checked.stderr, checked
        assert (invalid.returncode, invalid.stdout, invalid.stderr) == (1, b"", checked.stderr), invalid
        for other in ("--lex", "--check", "--emit-llvm", "--emit-object"):
            conflict = invoke(binary, "ordinary.cb", "--emit-object", other, cwd=root, capture_output=True)
            assert conflict.returncode == 2 and not conflict.stdout and conflict.stderr, conflict
        missing = subprocess.run([binary, "--emit-object"], env=environment, cwd=root, capture_output=True, timeout=30)
        assert (missing.returncode, missing.stdout, missing.stderr) == (2, b"", b"missing argument: source\n"), missing
    (root / "unsupported.cb").write_text("fn main(i32 argc, char** argv) -> i32 { return 0; discard argc % argc; }")
    unsupported = invoke(compiler, "unsupported.cb", "--emit-object", cwd=root, capture_output=True)
    emitted = invoke(compiler, "unsupported.cb", "--emit-llvm", cwd=root, capture_output=True)
    assert (unsupported.returncode, unsupported.stdout, unsupported.stderr) == (3, b"", emitted.stderr), unsupported
    with open("/dev/full", "wb") as stream:
        failed = invoke(compiler, "ordinary.cb", "--emit-object", cwd=root, stdout=stream, stderr=subprocess.PIPE)
        assert failed.returncode == 2 and b"output error" in failed.stderr, failed

print("PASS native object CLI (in-process ELF, deterministic, link and execute 42/43, failures)")
