"""Owned opaque native handle identity, never implicit byte backing."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
repo=Path(__file__).resolve().parents[4]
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
source=r'''extern "intrinsic" {
    fn abstract_acquire_handle(mut void* handle);
    fn abstract_release_handle(mut void* handle);
}
extern "C" abstract fn native_acquire() -> mut void* {
    mut void* handle = native_acquire();
    if (handle == nullptr) { return handle; }
    abstract_acquire_handle(handle);
    return handle;
}
extern "C" abstract fn native_close(mut void* handle) -> i32 {
    i32 status = native_close(handle);
    if (status != 0) { return status; }
    abstract_release_handle(handle);
    return status;
}
#["state": {"operation": "terminate"}]
extern "C" fn abort();
fn main(i32 argc, char** argv) -> i32 {
    mut void* handle = native_acquire();
    if (handle == nullptr) { return 0; }
    if (native_close(handle) != 0) { abort(); }
    return 0;
}
'''
cases={
    "opaque_handle":(source,None),
    "handle_not_memory":(source.replace("    if (native_close","    discard *((u08*)handle);\n    if (native_close"),"only 0 bytes are proven available"),
    "handle_double_close":(source.replace("    return 0;\n}", "    if (native_close(handle) != 0) { abort(); }\n    return 0;\n}"),"live resource"),
    "handle_leak":(source.replace("    if (native_close(handle) != 0) { abort(); }",""),"owned resource"),
    "forged_acquisition":(source.replace("abstract_acquire_handle(handle);","abstract_acquire_handle(nullptr);"),"actual observed native result"),
}
with tempfile.TemporaryDirectory(prefix="opaque-native-handle-proof-") as tmp:
    root=Path(tmp);(root/"cinnabar.yaml").write_text(manifest)
    def check(code):
        (root/"main.cb").write_text(code)
        return subprocess.run([compiler,"--batch","check","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
    for name,(code,diag) in cases.items():
        result=check(code);output=result.stdout+result.stderr
        if diag: assert result.returncode!=0 and diag in output,(name,output)
        else: assert result.returncode==0,(name,output)
        print(name,"PASS")
    # Real Win32 bindings checked on the host without trying to execute its ABI.
    for file in ("types.cb","concurrency.cb"):
        (root/file).write_bytes((repo/"libs/windows"/file).read_bytes())
    actual=(repo/"examples/thread-proof/main.cb").read_text().replace(
        "include <windows>;\nimport <windows>;\ninclude <clib>;\nimport <clib>;",
        'include "types.cb";\ninclude "concurrency.cb";\nimport "types.cb";\nimport "concurrency.cb";\n'
        '#["state": {"operation": "terminate"}]\nextern "C" fn abort();').replace("clib::abort()","abort()")
    result=check(actual);assert result.returncode==0,result.stdout+result.stderr
    print("actual_win32_thread","PASS")
    early=actual.replace("    if (win32::WaitForSingleObject", "    discard win32::CloseHandle(thread);\n    if (win32::WaitForSingleObject")
    result=check(early);assert result.returncode!=0 and "child remains outstanding" in result.stdout+result.stderr,result.stdout+result.stderr
    print("actual_win32_thread_early_close","PASS")
