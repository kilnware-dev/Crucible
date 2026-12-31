"""Prove native LLVM emission by assembling, verifying, linking and running."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
fixtures = Path(__file__).resolve().parent / "fixtures"


def invoke(path, *args, cwd):
    return subprocess.run([compiler, *args, path], cwd=cwd,
                          capture_output=True, timeout=30)


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    source = (fixtures / "llvm_native.cb").read_bytes()
    (root / "ordinary.cb").write_bytes(source)
    checked = invoke("ordinary.cb", "--check", cwd=root)
    assert (checked.returncode, checked.stdout, checked.stderr) == (0, b"", b""), checked
    emitted = invoke("ordinary.cb", "--emit-llvm", cwd=root)
    assert emitted.returncode == 0 and not emitted.stderr and emitted.stdout, emitted
    again = invoke("ordinary.cb", "--emit-llvm", cwd=root)
    assert (again.returncode, again.stdout, again.stderr) == (0, emitted.stdout, b""), again
    assert b"define i32 @main(i32 %p1, ptr %p2)" in emitted.stdout, emitted.stdout
    assert b"add nsw i8 " in emitted.stdout and b"icmp slt i8 " in emitted.stdout, emitted.stdout
    assert b"icmp ugt i8 " in emitted.stdout and b"phi i1 " in emitted.stdout, emitted.stdout
    (root / "ordinary.ll").write_bytes(emitted.stdout)
    subprocess.run(["llvm-as", "ordinary.ll", "-o", "ordinary.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["opt", "-passes=verify", "-disable-output", "ordinary.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", "ordinary.bc", "-o", "ordinary.o"],
                   cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get("CC", "cc"), "ordinary.o", "-o", "ordinary"], cwd=root, check=True, timeout=30)
    native = root / "ordinary"
    for arguments, expected in (([], 42), (["argument"], 43)):
        actual = subprocess.run([native, *arguments], cwd=root, capture_output=True, timeout=10)
        assert (actual.returncode, actual.stdout, actual.stderr) == (expected, b"", b""), actual

    # The proof-only native model is not emitted as a recursive body.
    model = b'extern "C" abstract fn abs(i32 value) -> i32 { if (value < 0) { raise "negative argument"; } i32 result = abs(value); return result; } fn main(i32 argc, char** argv) -> i32 { return abs(42); }'
    (root / "contract.cb").write_bytes(model)
    contract = invoke("contract.cb", "--emit-llvm", cwd=root)
    assert contract.returncode == 0 and not contract.stderr, contract
    assert b"declare i32 @abs(i32)" in contract.stdout and b"define i32 @abs" not in contract.stdout
    assert contract.stdout.count(b"call i32 @abs(i32 42)") == 1
    (root / "contract.ll").write_bytes(contract.stdout)
    subprocess.run(["llvm-as", "contract.ll", "-o", "contract.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["opt", "-passes=verify", "-disable-output", "contract.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", "contract.bc", "-o", "contract.o"], cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get("CC", "cc"), "contract.o", "-o", "contract"], cwd=root, check=True, timeout=30)
    outcome = subprocess.run([root / "contract"], cwd=root, capture_output=True, timeout=10)
    assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome
    (root / "invalid-contract.cb").write_bytes(model.replace(b"abs(42)", b"abs(-1)"))
    invalid = invoke("invalid-contract.cb", "--emit-llvm", cwd=root)
    assert invalid.returncode == 1 and not invalid.stdout and b"abstract contract rejected this calling context" in invalid.stderr, invalid

    helper_source = b'fn positive(i32 value) -> bool { return value > 0; } fn admissible(i32 value) -> bool { return positive(value) && value < 100; } extern "C" abstract fn abs(i32 value) -> i32 { if (!admissible(value)) { raise "not admissible"; } return abs(value); } fn main(i32 argc, char** argv) -> i32 { return abs(42); }'
    (root / "helper-contract.cb").write_bytes(helper_source)
    helper = invoke("helper-contract.cb", "--emit-llvm", cwd=root)
    assert helper.returncode == 0 and not helper.stderr and b"define i32 @abs" not in helper.stdout
    (root / "helper-contract.ll").write_bytes(helper.stdout)
    subprocess.run(["llvm-as", "helper-contract.ll", "-o", "helper-contract.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["opt", "-passes=verify", "-disable-output", "helper-contract.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", "helper-contract.bc", "-o", "helper-contract.o"], cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get("CC", "cc"), "helper-contract.o", "-o", "helper-contract"], cwd=root, check=True, timeout=30)
    outcome = subprocess.run([root / "helper-contract"], cwd=root, capture_output=True, timeout=10)
    assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome

    (root / "memory.cb").write_bytes((fixtures / "abstract_memory.cb").read_bytes())
    memory = invoke("memory.cb", "--emit-llvm", cwd=root)
    assert memory.returncode == 0 and not memory.stderr, memory
    assert b"declare ptr @malloc(" in memory.stdout and b"declare void @free(ptr)" in memory.stdout
    assert b"define ptr @malloc" not in memory.stdout and b"define void @free" not in memory.stdout
    (root / "memory.ll").write_bytes(memory.stdout)
    subprocess.run(["llvm-as", "memory.ll", "-o", "memory.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["opt", "-passes=verify", "-disable-output", "memory.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", "memory.bc", "-o", "memory.o"], cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get("CC", "cc"), "memory.o", "-o", "memory"], cwd=root, check=True, timeout=30)
    outcome = subprocess.run([root / "memory"], cwd=root, capture_output=True, timeout=10)
    assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome
    original = (root / "memory.cb").read_bytes()
    (root / "double-free.cb").write_bytes(original.replace(b"free(ptr);\n    return 42;", b"free(ptr);\n    free(ptr);\n    return 42;"))
    double_free = invoke("double-free.cb", "--emit-llvm", cwd=root)
    assert double_free.returncode == 1 and not double_free.stdout and b"invalid abstract memory transition" in double_free.stderr
    assert b"abstract memory state established here" in double_free.stderr, double_free

    wrapped = original[:original.index(b"fn main")] + b"fn acquire(usize size) -> mut void* { return malloc(size); } fn release(mut void* ptr) { free(ptr); } fn main(i32 argc, char** argv) -> i32 { mut void* ptr; ptr = acquire(1); release(ptr); return 42; }"
    (root / "wrapped.cb").write_bytes(wrapped)
    wrapper = invoke("wrapped.cb", "--emit-llvm", cwd=root)
    assert wrapper.returncode == 0 and not wrapper.stderr, wrapper
    (root / "wrapped.ll").write_bytes(wrapper.stdout)
    subprocess.run(["llvm-as", "wrapped.ll", "-o", "wrapped.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["opt", "-passes=verify", "-disable-output", "wrapped.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", "wrapped.bc", "-o", "wrapped.o"], cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get("CC", "cc"), "wrapped.o", "-o", "wrapped"], cwd=root, check=True, timeout=30)
    outcome = subprocess.run([root / "wrapped"], cwd=root, capture_output=True, timeout=10)
    assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome

    (root / "handle.cb").write_bytes((fixtures / "abstract_handle.cb").read_bytes())
    handle = invoke("handle.cb", "--emit-llvm", cwd=root)
    assert handle.returncode == 0 and not handle.stderr, handle
    assert b"declare ptr @tmpfile()" in handle.stdout and b"declare i32 @fclose(ptr)" in handle.stdout
    assert b"define ptr @tmpfile" not in handle.stdout and b"define i32 @fclose" not in handle.stdout
    assert b"getelementptr" not in handle.stdout and b"alloca i1" not in handle.stdout
    (root / "handle.ll").write_bytes(handle.stdout)
    subprocess.run(["llvm-as", "handle.ll", "-o", "handle.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["opt", "-passes=verify", "-disable-output", "handle.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", "handle.bc", "-o", "handle.o"], cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get("CC", "cc"), "handle.o", "-o", "handle"], cwd=root, check=True, timeout=30)
    outcome = subprocess.run([root / "handle"], cwd=root, capture_output=True, timeout=10)
    assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome

    # Reopened namespace blocks and out-of-line qualified definitions share
    # stable function IDs; LLVM receives one real definition for each body.
    (root / "namespaces.cb").write_bytes((fixtures / "namespaces.cb").read_bytes())
    scoped = invoke("namespaces.cb", "--emit-llvm", cwd=root)
    assert scoped.returncode == 0 and not scoped.stderr and scoped.stdout.count(b"define ") == 9, scoped
    (root / "namespaces.ll").write_bytes(scoped.stdout)
    subprocess.run(["llvm-as", "namespaces.ll", "-o", "namespaces.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["opt", "-passes=verify", "-disable-output", "namespaces.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", "namespaces.bc", "-o", "namespaces.o"],
                   cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get("CC", "cc"), "namespaces.o", "-o", "namespaces"], cwd=root, check=True, timeout=30)
    outcome = subprocess.run([root / "namespaces"], cwd=root, capture_output=True, timeout=10)
    assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome

    (root / "overloads.cb").write_bytes((fixtures / "overloads.cb").read_bytes())
    overloaded = invoke("overloads.cb", "--emit-llvm", cwd=root)
    assert overloaded.returncode == 0 and not overloaded.stderr and overloaded.stdout.count(b"define ") == 6, overloaded
    assert overloaded.stdout.count(b"call i32 @__crucible_f") == 5, overloaded.stdout
    (root / "overloads.ll").write_bytes(overloaded.stdout)
    subprocess.run(["llvm-as", "overloads.ll", "-o", "overloads.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["opt", "-passes=verify", "-disable-output", "overloads.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", "overloads.bc", "-o", "overloads.o"],
                   cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get("CC", "cc"), "overloads.o", "-o", "overloads"], cwd=root, check=True, timeout=30)
    outcome = subprocess.run([root / "overloads"], cwd=root, capture_output=True, timeout=10)
    assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome

    (root / "prototypes.cb").write_bytes((fixtures / "prototypes.cb").read_bytes())
    declared = invoke("prototypes.cb", "--emit-llvm", cwd=root)
    assert declared.returncode == 0 and not declared.stderr and declared.stdout.count(b"define ") == 3, declared
    (root / "prototypes.ll").write_bytes(declared.stdout)
    subprocess.run(["llvm-as", "prototypes.ll", "-o", "prototypes.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["opt", "-passes=verify", "-disable-output", "prototypes.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", "prototypes.bc", "-o", "prototypes.o"],
                   cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get("CC", "cc"), "prototypes.o", "-o", "prototypes"], cwd=root, check=True, timeout=30)
    outcome = subprocess.run([root / "prototypes"], cwd=root, capture_output=True, timeout=10)
    assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome

    (root / "division.cb").write_bytes((fixtures / "division.cb").read_bytes())
    divided = invoke("division.cb", "--emit-llvm", cwd=root)
    assert divided.returncode == 0 and not divided.stderr, divided
    for opcode in (b"sdiv i32", b"srem i32", b"udiv i32", b"urem i32"):
        assert opcode in divided.stdout, (opcode, divided.stdout)
    (root / "division.ll").write_bytes(divided.stdout)
    subprocess.run(["llvm-as", "division.ll", "-o", "division.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["opt", "-passes=verify", "-disable-output", "division.bc"], cwd=root, check=True, timeout=30)
    subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", "division.bc", "-o", "division.o"],
                   cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get("CC", "cc"), "division.o", "-o", "division"], cwd=root, check=True, timeout=30)
    outcome = subprocess.run([root / "division"], cwd=root, capture_output=True, timeout=10)
    assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome

    for name, opcodes in (
        ("wide_integer", (b"mul nsw i128", b"mul i128", b"sdiv i128", b"udiv i128", b"srem i128", b"urem i128")),
        ("shifts", (b"shl i8", b"ashr i32", b"shl i128", b"lshr i128", b"lshr i8")),
        ("casts", (b"sext i8", b"zext i8", b"trunc i128")),
    ):
        (root / f"{name}.cb").write_bytes((fixtures / f"{name}.cb").read_bytes())
        result = invoke(f"{name}.cb", "--emit-llvm", cwd=root)
        assert result.returncode == 0 and not result.stderr, result
        for opcode in opcodes:
            assert opcode in result.stdout, (opcode, result.stdout)
        (root / f"{name}.ll").write_bytes(result.stdout)
        subprocess.run(["llvm-as", f"{name}.ll", "-o", f"{name}.bc"], cwd=root, check=True, timeout=30)
        subprocess.run(["opt", "-passes=verify", "-disable-output", f"{name}.bc"], cwd=root, check=True, timeout=30)
        subprocess.run(["llc", "-filetype=obj", "-relocation-model=pic", f"{name}.bc", "-o", f"{name}.o"],
                       cwd=root, check=True, timeout=30)
        subprocess.run([os.environ.get("CC", "cc"), f"{name}.o", "-o", name], cwd=root, check=True, timeout=30)
        outcome = subprocess.run([root / name], cwd=root, capture_output=True, timeout=10)
        assert (outcome.returncode, outcome.stdout, outcome.stderr) == (42, b"", b""), outcome

    # Frontend failure must not emit anything to stdout; preserve the exact
    # diagnostic from --check instead of passing malformed text to LLVM.
    (root / "mismatch.cb").write_bytes((fixtures / "type_mismatch.cb").read_bytes())
    checked = invoke("mismatch.cb", "--check", cwd=root)
    emitted = invoke("mismatch.cb", "--emit-llvm", cwd=root)
    assert checked.returncode == 1 and checked.stderr, checked
    assert (emitted.returncode, emitted.stdout, emitted.stderr) == (1, b"", checked.stderr), emitted

    prefix = b"fn main(i32 argc, char** argv) -> i32 { "
    cases = (
        (b"return argc << argc; }", "outside native LLVM subset: this runtime operation"),
        (b"return argc << 32; }", "outside native LLVM subset: this runtime operation"),
        (b"return argc >> -1; }", "outside native LLVM subset: this runtime operation"),
        (b"u128 wide = 1; wide <<= 128; return 0; }", "outside native LLVM subset: this runtime operation"),
        (b"u08 narrow = 0; narrow >>= 8; return 0; }", "outside native LLVM subset: this runtime operation"),
        (b"return argc / argc; }", "outside native LLVM subset: this runtime operation"),
        (b"return argc / 0; }", "outside native LLVM subset: this runtime operation"),
        (b"return argc / -1; }", "outside native LLVM subset: this runtime operation"),
        (b"argc /= 0; return argc; }", "outside native LLVM subset: this runtime operation"),
        (b"argc %= -1; return argc; }", "outside native LLVM subset: this runtime operation"),
        (b"return 0; discard argc % argc; }", "outside native LLVM subset: this runtime operation"),
        (b"return 0; } export fn helper() -> i32 { return 1; }",
         "outside native LLVM subset: exported function"),
    )
    for rest, detail in cases:
        (root / "omitted.cb").write_bytes(prefix + rest)
        checked = invoke("omitted.cb", "--check", cwd=root)
        assert (checked.returncode, checked.stdout, checked.stderr) == (0, b"", b""), checked
        emitted = invoke("omitted.cb", "--emit-llvm", cwd=root)
        assert emitted.returncode == 3 and not emitted.stdout, emitted
        assert b": unsupported code generation (byte offset " in emitted.stderr, emitted
        assert emitted.stderr.endswith(detail.encode() + b"\n"), emitted

    # Contradictory or missing modes fail before publishing IR.
    contradictory = invoke("ordinary.cb", "--emit-llvm", "--check", cwd=root)
    assert contradictory.returncode == 2 and not contradictory.stdout and b"conflicting options" in contradictory.stderr
    missing = subprocess.run([compiler, "--emit-llvm"], cwd=root, capture_output=True, timeout=30)
    assert (missing.returncode, missing.stdout, missing.stderr) == (2, b"", b"missing argument: source\n"), missing

print("PASS native LLVM CLI (deterministic IR, LLVM verify/link, exit 42/43, invalid and unsupported)")
