"""Focused checked pointer subtraction and one-past provenance."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
manifest = """version: "2026.12"
project:
  name: PointerRetreat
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

entry = "fn main(i32 argc, char** argv) -> i32 { BODY }"
array = "i32[2] arr = {10, 20}; i32* p = &arr[0]; i32* end = p + 2; "

cases = [
    ("exact_one_past_retreat", entry.replace("BODY", array + "i32* q = end - 1; return *q;"), True),
    ("bounded_dynamic_retreat", entry.replace("BODY", array + "if (argc >= 1 && argc <= 2) { i32* q = end - argc; return *q; } return 0;"), True),
    ("narrow_index_retreat", entry.replace("BODY", array + "u08 count = 1; i32* q = end - count; return *q;"), True),
    ("before_start_rejected", entry.replace("BODY", array + "i32* q = end - 3; return *q;"), False),
    ("one_past_dereference_rejected", entry.replace("BODY", array + "i32* q = end - 0; return *q;"), False),
    ("unbounded_retreat_rejected", entry.replace("BODY", array + "i32* q = end - argc; return *q;"), False),
    ("one_past_alias_rejected", entry.replace("BODY", "i32[2] arr = {10, 20}; i32* p = &arr[0]; i32 mut** pp = &p; *pp = p + 2; return *p;"), False),
    ("dead_array_rejected", entry.replace("BODY", "i32* end; { i32[2] arr = {10, 20}; end = &arr[0] + 2; } i32* q = end - 1; return *q;"), False),
    ("ended_allocation_rejected", """
export namespace runtime { abstract #memory heap; }
extern "C" abstract fn malloc(usize size) -> mut void* {
    mut void* ptr = malloc(size);
    if (ptr == nullptr) { return ptr; }
    runtime::heap += { ptr, size, 16 };
    return ptr;
}
extern "C" abstract fn free(mut void* ptr) { free(ptr); if (ptr == nullptr) { return; } runtime::heap -= ptr; }
fn main(i32 argc, char** argv) -> i32 {
    mut void* storage = malloc(8);
    if (storage == nullptr) { return 0; }
    mut u08* p = (mut u08*)storage;
    mut u08* end = p + 2;
    free(storage);
    mut u08* q = end - 1;
    return (i32)*q;
}
""", False),
]

with tempfile.TemporaryDirectory(prefix="crucible-pointer-retreat-") as temporary:
    root = Path(temporary)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for name, body, valid in cases:
        (root / "main.cb").write_text(body, encoding="utf-8")
        run = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "test"], cwd=root,
                             capture_output=True, text=True, timeout=60)
        output = run.stdout + run.stderr
        print(name, "exit", run.returncode, flush=True)
        assert (run.returncode == 0 if valid else run.returncode != 0 and "CAT1010" in output), (name, output)
