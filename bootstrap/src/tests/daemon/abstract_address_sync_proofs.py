"""Actual Win32 address synchronization: memory safety, not progress facts."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve();repo=Path(__file__).resolve().parents[4]
manifest="""version: "2026.12"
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
source=r'''include "types.cb";
include "concurrency.cb";
import "types.cb";
import "concurrency.cb";
extern "intrinsic" {
    fn atomic_load(i32& value, u08 ordering) -> i32;
    fn atomic_store(mut i32& value, i32 desired, u08 ordering);
}
#["state": {"operation": "terminate"}]
extern "C" fn abort();
extern "system" fn worker(mut void* context) -> u32 {
    mut i32* value = (mut i32*)context;
    atomic_store(@*value, 7, 4);
    win32::WakeByAddressSingle(value);
    return 0;
}
fn main(i32 argc, char** argv) -> i32 {
    i32 value = 2;
    i32 expected = 2;
    mut void* thread = win32::CreateThread(nullptr, 0, &worker, &value, 0, nullptr);
    if (thread == nullptr) { return 0; }
    discard win32::WaitOnAddress(&value, &expected, 4, 0);
    win32::WakeByAddressAll(&value);
    if (win32::WaitForSingleObject(thread, win32::INFINITE) != win32::WAIT_OBJECT_0) { abort(); }
    if (win32::CloseHandle(thread) == win32::BOOL::FALSE) { abort(); }
    return 0;
}
'''
cases={
    "shared_atomic_wait":(source,None),
    "mixed_ordinary_write":(source.replace("atomic_store(@*value, 7, 4);","*value = 7;"),"mixed atomic and ordinary accesses"),
    "wrong_wait_width":(source.replace("&expected, 4, 0","&expected, 2, 0"),"actual requested width"),
    "invalid_wait_width":(source.replace("&expected, 4, 0","&expected, 3, 0"),"proved 1, 2, 4 or 8"),
    "uninitialized_expected":(source.replace('extern "intrinsic" {',
        'extern "intrinsic" fn abstract_observe_output(mut i32* output, bool initialized);\n'
        'extern "C" abstract fn invalidate_output(mut i32* output) { invalidate_output(output); abstract_observe_output(output, false); }\n'
        'extern "intrinsic" {').replace("i32 expected = 2;","i32 expected = 2; invalidate_output(&expected);"),"initialized"),
    "notify_dead_address":(source.replace("win32::WakeByAddressAll(&value);","win32::WakeByAddressAll(nullptr);"),"exact live integral object"),
    "wake_does_not_prove_new_value":(source.replace("win32::WakeByAddressAll(&value);","discard 1 / atomic_load(value, 4);"),"division requires a proven nonzero divisor"),
}
with tempfile.TemporaryDirectory(prefix="native-address-sync-") as directory:
    root=Path(directory);(root/"cinnabar.yaml").write_text(manifest)
    for file in ("types.cb","concurrency.cb"):
        (root/file).write_bytes((repo/"libs/windows"/file).read_bytes())
    for name,(code,diag) in cases.items():
        (root/"main.cb").write_text(code)
        result=subprocess.run([compiler,"--batch","check","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
        output=result.stdout+result.stderr
        if diag: assert result.returncode!=0 and diag in output,(name,output)
        else: assert result.returncode==0,(name,output)
        print(name,"PASS")
