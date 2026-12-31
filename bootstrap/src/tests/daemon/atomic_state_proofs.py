"""Sequential compiler atomic effects; do not imply concurrent safety."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
manifest = """version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
"""
bindings = """extern "intrinsic" fn atomic_load(i32& object, u08 ordering) -> i32;
extern "intrinsic" fn atomic_store(mut i32& object, i32 value, u08 ordering);
extern "intrinsic" fn atomic_exchange(mut i32& object, i32 value, u08 ordering) -> i32;
extern "intrinsic" fn atomic_compare_exchange(mut i32& object, i32 expected, i32 desired, u08 success, u08 failure) -> i32;
extern "intrinsic" fn atomic_fetch_add(mut i32& object, i32 value, u08 ordering) -> i32;
extern "intrinsic" fn atomic_fetch_sub(mut i32& object, i32 value, u08 ordering) -> i32;
extern "intrinsic" fn atomic_fetch_or(mut i32& object, i32 value, u08 ordering) -> i32;
extern "intrinsic" fn atomic_fetch_and(mut i32& object, i32 value, u08 ordering) -> i32;
extern "intrinsic" fn atomic_fetch_xor(mut i32& object, i32 value, u08 ordering) -> i32;
fn write(mut i32& object, i32 value) { atomic_store(@object, value, 4); }
fn read(i32& object) -> i32 { return atomic_load(object, 4); }
"""
def main(body):
    return bindings + "fn main(i32 argc, char** argv) -> i32 { " + body + " }"
# Unreachable invalid reads require actual proof of the known value, not
# merely a successful native execution of an ordinary runtime comparison.
invalid = "i32* bad = nullptr; return *bad;"
positive = main("""i32 object;
    write(@object, 4);
    if (read(object) != 4) { """ + invalid + """ }
    if (atomic_exchange(@object, 8, 4) != 4) { """ + invalid + """ }
    if (atomic_compare_exchange(@object, 0, 7, 4, 4) != 8) { """ + invalid + """ }
    if (atomic_load(object, 4) != 8) { """ + invalid + """ }
    if (atomic_compare_exchange(@object, 8, 7, 4, 4) != 8) { """ + invalid + """ }
    if (atomic_fetch_add(@object, 2, 4) != 7) { """ + invalid + """ }
    if (atomic_fetch_sub(@object, 1, 4) != 9) { """ + invalid + """ }
    if (atomic_fetch_or(@object, 2, 4) != 8) { """ + invalid + """ }
    if (atomic_fetch_and(@object, 3, 4) != 10) { """ + invalid + """ }
    if (atomic_fetch_xor(@object, 1, 4) != 2) { """ + invalid + """ }
    if (read(object) != 3) { """ + invalid + """ }
    if (object != 3) { """ + invalid + """ }
    return 0;
""")
wrapping = """extern "intrinsic" fn atomic_fetch_add(mut i08& object, i08 value, u08 ordering) -> i08;
extern "intrinsic" fn atomic_fetch_sub(mut u08& object, u08 value, u08 ordering) -> u08;
extern "intrinsic" fn atomic_load(i08& object, u08 ordering) -> i08;
extern "intrinsic" fn atomic_load(u08& object, u08 ordering) -> u08;
fn main(i32 argc, char** argv) -> i32 {
    i08 signed_value = 127;
    if (atomic_fetch_add(@signed_value, (i08)1, 4) != 127) { """ + invalid + """ }
    if (atomic_load(signed_value, 4) != -128) { """ + invalid + """ }
    u08 unsigned_value = 0;
    if (atomic_fetch_sub(@unsigned_value, (u08)1, 4) != 0) { """ + invalid + """ }
    if (atomic_load(unsigned_value, 4) != 255) { """ + invalid + """ }
    return 0;
}
"""
negative = {
    "invalid_load_order": (main("i32 value = 0; discard atomic_load(value, 2); return 0;"), "proved valid memory order"),
    "invalid_store_order": (main("i32 value = 0; atomic_store(@value, 1, 1); return 0;"), "proved valid memory order"),
    "unknown_order": (main("i32 value = 0; discard atomic_load(value, (u08)argc); return 0;"), "proved valid memory order"),
    "invalid_cas_failure": (main("i32 value = 0; discard atomic_compare_exchange(@value, 0, 1, 2, 1); return 0;"), "valid success and failure memory orders"),
    "invalid_cas_release_failure": (main("i32 value = 0; discard atomic_compare_exchange(@value, 0, 1, 4, 2); return 0;"), "valid success and failure memory orders"),
    "invalid_rmw_order": (main("i32 value = 0; discard atomic_fetch_add(@value, 1, 5); return 0;"), "proved valid memory order"),
    "uninitialized": ("""abstract #memory memory;
extern "C" abstract fn malloc(usize size) -> mut void* {
    mut void* ptr = malloc(size);
    if (ptr == nullptr) { return ptr; }
    memory += { ptr, size, 4 };
    return ptr;
}
""" + main("mut i32* ptr = (mut i32*)malloc(4); if (ptr == nullptr) { return 0; } new i32(void) @ (ptr); return atomic_load(*ptr, 4);"), "initialized"),
    "invalid_lifetime": (main("mut i32* ptr = nullptr; { i32 object = 0; ptr = &object; } atomic_store(@*ptr, 1, 4); return 0;"), "lifetime"),
    "null": (main("i32* ptr = nullptr; return atomic_load(*ptr, 4);"), "live region"),
    "possibly_failed_cas": (main("i32 object = argc; discard atomic_compare_exchange(@object, 0, 7, 4, 4); if (object != 7) { " + invalid + " } return 0;"), "live region"),
    "failed_cas_preserves": (main("i32 object = 8; discard atomic_compare_exchange(@object, 0, 7, 4, 4); if (object == 8) { " + invalid + " } return 0;"), "live region"),
}
with tempfile.TemporaryDirectory(prefix="atomic-proofs-") as temp:
    root = Path(temp)
    (root / "cinnabar.yaml").write_text(manifest)
    for name, (source, diagnostic) in {"sequential": (positive,None), "wrapping": (wrapping,None), **negative}.items():
        (root / "main.cb").write_text(source)
        result = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "app"], cwd=root,
                                capture_output=True,text=True,timeout=60)
        output = result.stdout + result.stderr
        assert (result.returncode == 0 if diagnostic is None else result.returncode != 0 and diagnostic in output), (name,output)
        print(name,"PASS",flush=True)
    (root / "main.cb").write_text(positive)
    result = subprocess.run([compiler, "--batch", "build", "cinnabar.yaml", "app"], cwd=root,
                            capture_output=True,text=True,timeout=60)
    assert result.returncode == 0,result.stdout+result.stderr
    artifact = root / ".build/checked" / ("app.exe" if sys.platform == "win32" else "app")
    assert subprocess.run([artifact],timeout=10).returncode == 0

# An independent library transition over its own mutable scalar does not
# enter foreign code when the operation is a compiler-bound intrinsic.
# Arbitrary external calls still need an interference contract.
with tempfile.TemporaryDirectory(prefix="atomic-library-proofs-") as temp:
    root = Path(temp)
    (root / "cinnabar.yaml").write_text(manifest.replace("type: executable", "type: static"))
    library = bindings + """mut i32 counter = 0;
export fn current() -> i32 { return atomic_load(counter, 1); }
export fn update(i32 value) { atomic_store(@counter, value, 2); }
"""
    cases = {
        "closed_atomic_library": (library, None),
        "closed_atomic_bad_load": (library.replace("atomic_load(counter, 1)", "atomic_load(counter, 2)"), "proved valid memory order"),
        "closed_atomic_bad_store": (library.replace("atomic_store(@counter, value, 2)", "atomic_store(@counter, value, 1)"), "proved valid memory order"),
        "opaque_foreign_interference": (library + 'extern "C" fn foreign_observe() -> i32;\nexport fn foreign_entry() -> i32 { discard current(); return foreign_observe(); }\n', "verified foreign interference contract"),
    }
    for name, (source, diagnostic) in cases.items():
        (root / "main.cb").write_text(source)
        result = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "app"], cwd=root,
                                capture_output=True, text=True, timeout=60)
        output = result.stdout + result.stderr
        assert (result.returncode == 0 if diagnostic is None else result.returncode != 0 and diagnostic in output), (name, output)
        print(name, "PASS", flush=True)
