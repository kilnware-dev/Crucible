"""Focused caller-boundary native handle precondition propagation checks.

Only semantic checks; no native artifacts are built or executed. Actual
Win32 contracts are copied as source, as in the existing concurrency witnesses.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
repo = Path(__file__).resolve().parents[4]
manifest = """version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: KIND
    entry: ENTRY
"""
bindings = r'''include "types.cb";
include "concurrency.cb";
import "types.cb";
import "concurrency.cb";
#["state": {"operation": "terminate"}]
extern "C" fn abort();
extern "intrinsic" fn abstract_acquire_handle(mut void* handle);
extern "C" abstract fn native_acquire() -> mut void* {
    mut void* handle = native_acquire();
    if (handle == nullptr) { return handle; }
    abstract_acquire_handle(handle);
    return handle;
}
'''
helpers = r'''fn wait_only(win32::HANDLE handle) {
    if (win32::WaitForSingleObject(handle, win32::INFINITE) != win32::WAIT_OBJECT_0) { abort(); }
}
fn wait_and_close(win32::HANDLE handle) {
    wait_only(handle);
    if (win32::CloseHandle(handle) == win32::BOOL::FALSE) { abort(); }
}
'''
borrow = r'''win32::HANDLE handle = win32::GetStdHandle((u32)0xfffffff5);
    if (handle == nullptr || handle == (win32::HANDLE)(ptrdiff)-1) { return 0; }
    '''
owned = r'''win32::HANDLE handle = native_acquire();
    if (handle == nullptr) { return 0; }
    '''
# The public library boundary must independently infer both preconditions.
# Source replay still checks actual callers, with no opaque output/permission.
static_valid = bindings + helpers + r'''
export fn process_wait(win32::HANDLE handle) { wait_only(handle); }
export fn process_join(win32::HANDLE handle) { wait_and_close(handle); }
'''
def main(body):
    return bindings + helpers + "fn main(i32 argc, char** argv) -> i32 {\n    " + body + "\n    return 0;\n}\n"

# A native contract may not use a witness of one input to justify another.
wrong_witness = bindings + r'''
extern "intrinsic" {
    fn abstract_require_handle_use(win32::HANDLE address, bool allow_borrowed);
    fn abstract_wait_handle(win32::HANDLE address);
}
extern "C" abstract fn wait_wrong(win32::HANDLE first, win32::HANDLE second) -> u32 {
    abstract_require_handle_use(first, true);
    u32 status = wait_wrong(first, second);
    if (status != 0) { return status; }
    abstract_wait_handle(second);
    return status;
}
export fn bad(win32::HANDLE first, win32::HANDLE second) {
    discard wait_wrong(first, second);
}
'''
cases = [
    ("symbolic_exported_wait_and_join", "static", static_valid, ()),
    ("concrete_owned_join", "executable", main(owned + "wait_and_close(handle);"), ()),
    ("concrete_borrowed_wait", "executable", main(borrow + "wait_only(handle);"), ()),
    ("concrete_borrowed_close", "executable", main(borrow + "wait_and_close(handle);"), ("live owned or explicitly borrowed opaque handle identity", "release requires")),
    ("raw_pointer_not_handle", "executable", main("i32 value = 7; wait_only((mut void*)&value);"), ("native operation requires a live", "opaque handle")),
    ("stale_after_close", "executable", main(owned + "win32::HANDLE alias = handle; if (win32::CloseHandle(alias) == win32::BOOL::FALSE) { abort(); } wait_only(handle);"), ("live owned or explicitly borrowed", "invalidated lifetime", "dead", "dangling")),
    ("wrong_symbolic_witness", "static", wrong_witness, ("native wait requires an exact live owned or observed borrowed opaque handle",)),
]
for name, kind, source, diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix="inferred-win32-handle-") as directory:
        root = Path(directory)
        for file in ("types.cb", "concurrency.cb"):
            (root/file).write_bytes((repo/"libs/windows"/file).read_bytes())
        if kind == "static":
            (root/"api.cb").write_text(source, encoding="utf-8")
            (root/"main.cb").write_text('module app { include "api.cb"; import "api.cb"; }', encoding="utf-8")
        else:
            (root/"main.cb").write_text(source, encoding="utf-8")
        (root/"cinnabar.yaml").write_text(manifest.replace("KIND", kind).replace("ENTRY", "main.cb"), encoding="utf-8")
        result = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "app"],
                                cwd=root, text=True, capture_output=True, timeout=60)
        output = result.stdout + result.stderr
        if diagnostics:
            assert result.returncode != 0 and "CAT1010" in output and any(d in output for d in diagnostics), (name, output)
        else:
            assert result.returncode == 0, (name, output)
        print(name, "PASS", flush=True)
