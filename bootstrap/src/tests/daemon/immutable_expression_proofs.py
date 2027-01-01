"""Focused path-local integer identity and branch-correlation proofs."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
manifest = """version: "2026.12"
project:
  name: ImmutableExpressions
compiler: crucible
default_target: test
defaults:
  platform: host
  profile: checked
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  test:
    type: executable
    entry: main.cb
"""

storage = """
export namespace runtime { abstract #memory heap; }
extern "C" abstract fn malloc(usize size) -> mut void* {
    mut void* ptr = malloc(size);
    if (ptr == nullptr) { return ptr; }
    runtime::heap += { ptr, size, 16 };
    return ptr;
}
extern "C" abstract fn free(mut void* ptr) {
    free(ptr);
    if (ptr == nullptr) { return; }
    runtime::heap -= ptr;
}
fn main(i32 argc, char** argv) -> i32 {
    mut void* p = malloc(64);
    mut void* q = malloc(64);
    mut void* tmp = p;
    if (argc == 2) { p = q; }
    SECOND
    free(p);
    free(q);
    return 0;
}
"""

bounds = """
extern "C" abstract fn rand() -> i32 { return rand(); }
fn test(i32 i, i32 j) -> i32 {
    i32[10] arr = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    if (i >= 0 && j >= 0 && i < 10 && j < 10 && i + j < 10) {
        RETURN
    }
    return 0;
}
fn main(i32 argc, char** argv) -> i32 {
    i32 i = rand();
    i32 j = rand();
    return test(i, j);
}
"""

cases = [
    ("repeated_equal_swap", storage.replace("SECOND", "if (argc == 2) { q = tmp; }"), True),
    ("commuted_equal_swap", storage.replace("SECOND", "if (2 == argc) { q = tmp; }"), True),
    ("inverse_condition_swap", storage.replace("SECOND", "if (argc != 2) {} else { q = tmp; }"), True),
    ("different_constant_not_correlated", storage.replace("SECOND", "if (argc == 3) { q = tmp; }"), False),
    ("mutated_condition_not_correlated", storage.replace("if (argc == 2) { p = q; }", "i32 current = argc; if (current == 2) { p = q; }").replace("SECOND", "current = 2; if (current == 2) { q = tmp; }"), False),
    ("repeated_sum", bounds.replace("RETURN", "return arr[i + j];"), True),
    ("commuted_sum", bounds.replace("RETURN", "return arr[j + i];"), True),
    ("changed_sum", bounds.replace("RETURN", "return arr[i + j + 1];"), False),
    ("changed_operand", bounds.replace("RETURN", "i32 changed = j; changed = 9; return arr[i + changed];"), False),
    ("independent_operand", bounds.replace("RETURN", "i32 k = rand(); return arr[i + k];"), False),
    ("overflow_not_waived", bounds.replace("i >= 0 && j >= 0 && i < 10 && j < 10 && ", "" ).replace("RETURN", "return arr[i + j];"), False),
]

with tempfile.TemporaryDirectory(prefix="crucible-immutable-expressions-") as temporary:
    root = Path(temporary)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for name, body, valid in cases:
        (root / "main.cb").write_text(body, encoding="utf-8")
        run = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "test"], cwd=root,
                             capture_output=True, text=True, timeout=60)
        output = run.stdout + run.stderr
        print(name, "exit", run.returncode, flush=True)
        assert (run.returncode == 0 if valid else run.returncode != 0 and "CAT1010" in output), (name, output)
