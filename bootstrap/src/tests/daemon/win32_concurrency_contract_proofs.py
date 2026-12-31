"""Actual Win32 concurrency contracts, host-independent checker witnesses."""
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
bindings=r'''include "types.cb";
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
thread=r'''extern "system" fn worker(mut void* context) -> u32 {
    u32 first = win32::GetCurrentThreadId();
    win32::Sleep(0);
    discard win32::SwitchToThread();
    discard win32::GetActiveProcessorCount(win32::ALL_PROCESSOR_GROUPS);
    i64 ticks = 0;
    if (win32::QueryPerformanceCounter(&ticks) != win32::BOOL::FALSE) { discard ticks; }
    if (win32::GetCurrentThreadId() != first) { i32* bad = nullptr; discard *bad; }
    mut i32* value = (mut i32*)context;
    *value = 7;
    return 0;
}
fn main(i32 argc, char** argv) -> i32 {
    i32 value = 2;
    u32 parent = win32::GetCurrentThreadId();
    u32 child;
    mut void* handle = win32::CreateThread(nullptr, 0, &worker, &value, 0, &child);
    if (handle == nullptr) { return 0; }
    if (child == parent || win32::GetCurrentThreadId() != parent) { i32* bad = nullptr; discard *bad; }
    if (win32::WaitForSingleObject(handle, 0) != win32::WAIT_OBJECT_0) { abort(); }
    discard win32::WaitForSingleObject(handle, 0);
    if (win32::CloseHandle(handle) == win32::BOOL::FALSE) { abort(); }
    return value - 7;
}
'''
file_wait=r'''fn main(i32 argc, char** argv) -> i32 {
    mut void* handle = native_acquire();
    if (handle == nullptr) { return 0; }
    discard win32::WaitForSingleObject(handle, 20);
    if (win32::CloseHandle(handle) == win32::BOOL::FALSE) { abort(); }
    return 0;
}
'''
output=r'''fn main(i32 argc, char** argv) -> i32 {
    i64 ticks = 0;
    if (win32::QueryPerformanceCounter(&ticks) == win32::BOOL::FALSE) { return 0; }
    discard ticks;
    if (win32::QueryPerformanceFrequency(&ticks) == win32::BOOL::FALSE) { return 0; }
    discard ticks;
    return 0;
}
'''
cases={
    "actual_thread_id_and_finite_wait":(bindings+thread,None),
    "owned_nonthread_wait":(bindings+file_wait,None),
    "actual_output_success":(bindings+output,None),
    "actual_filetime_record":(bindings+"fn main(i32 argc, char** argv) -> i32 { win32::FILETIME time; win32::GetSystemTimePreciseAsFileTime(&time); discard time.dwLowDateTime; discard time.dwHighDateTime; return 0; }",None),
    "actual_output_failure":(bindings+output.replace("if (win32::QueryPerformanceCounter(&ticks) == win32::BOOL::FALSE) { return 0; }","discard win32::QueryPerformanceCounter(&ticks);"),"initialized"),
    "nonthread_wait_does_not_join_child":(bindings+thread.replace("    i32 value = 2;","    mut void* other = native_acquire(); if (other == nullptr) { return 0; }\n    i32 value = 2;").replace("if (win32::WaitForSingleObject(handle, 0) != win32::WAIT_OBJECT_0) { abort(); }","if (win32::WaitForSingleObject(other, 0) != win32::WAIT_OBJECT_0) { abort(); }\n    discard value;"),"access conflicts with an outstanding child thread"),
}
with tempfile.TemporaryDirectory(prefix="win32-concurrency-contract-") as directory:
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
