"""Synchronous typed foreign output and scalar effects, without ownership or synchronization."""
import pathlib
import shutil
import platform
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
manifest = """version: "2026.12"
project:
  name: ForeignOutputProof
default_target: app
defaults:
  profile: proof
profiles:
  proof:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
"""

# The compiler's existing fence intrinsic lowers to a trap for invalid
# ordering. A valid fence neither grants ownership nor publishes a child.
fence = """extern "intrinsic" fn atomic_fence(u08 ordering);
fn main(i32 argc, char** argv) -> i32 {
    atomic_fence(4);
    return 0;
}"""
cases = {"fence": (fence, None)}

if sys.platform.startswith("linux") and platform.machine().lower() in ("x86_64", "amd64"):
    # The Linux LP64 timespec and time_t representations.
    bindings = """
class timespec { i64 seconds; i64 nanoseconds; };
#["state": {"operation": "output", "destination": "result", "success": 0, "arguments": {"clock_id": 0}}]
extern "C" fn clock_gettime(i32 clock_id, mut timespec* result) -> i32;
#["state": {"operation": "output", "destination": "result", "failure": -1}]
extern "C" fn time(mut i64* result) -> i64;
#["state": {"operation": "scalar"}]
extern "C" fn getpid() -> i32;
"""
    running_child = """extern "intrinsic" fn atomic_fence(u08 ordering);
        #["state": {"operation": "scalar"}]
        extern "C" fn sched_yield() -> i32;
        #["state": {"operation": "spawn", "family": "pthread", "handle": "handle",
                    "entry": "entry", "context": "context", "success": 0,
                    "arguments": {"attributes": nullptr}}]
        extern "C" fn pthread_create(mut usize* handle, void* attributes, (extern "C" fn(mut void*) -> mut void*)* entry, mut void* context) -> i32;
        #["state": {"operation": "join", "family": "pthread", "handle": "handle",
                    "success": 0, "arguments": {"result": nullptr}}]
        extern "C" fn pthread_join(usize handle, mut void** result) -> i32;
        #["state": {"operation": "terminate"}]
        extern "C" fn abort();
        extern "C" fn worker(mut void* context) -> mut void* { return nullptr; }
        fn main(i32 argc, char** argv) -> i32 {
            mut i32 value = 2;
            usize thread;
            if (pthread_create(&thread, nullptr, &worker, &value) != 0) { return 0; }
            atomic_fence(4);
            if (pthread_join(thread, nullptr) != 0) { abort(); }
            return 0;
        }"""
    cases.update({
        "fence_not_join": (running_child, "foreign effects while a child thread is active"),
        "yield_not_join": (running_child.replace("atomic_fence(4);", "discard sched_yield();"), "foreign effects while a child thread is active"),
        "output_dangling": (bindings+"""fn main(i32 argc, char** argv) -> i32 {
            mut i64* pointer = nullptr;
            { i64 value; pointer = &value; }
            discard time(pointer);
            return 0;
        }""", "invalidated lifetime"),
        "record_output": (bindings+"""fn main(i32 argc, char** argv) -> i32 {
            timespec value;
            if (clock_gettime(0, &value) != 0) { return 0; }
            if (value.seconds < 0 || value.nanoseconds < 0) { return 1; }
            return 0;
        }""", None),
        "scalar_output_wrapper": (bindings+"""fn read(mut i64* result) -> i64 { return time(result); }
        fn main(i32 argc, char** argv) -> i32 {
            i64 value;
            if (read(&value) == -1) { return 0; }
            if (value < 0 || getpid() <= 0) { return 1; }
            return 0;
        }""", None),
        "output_failure_uninitialized": (bindings+"""fn main(i32 argc, char** argv) -> i32 {
            i64 value;
            if (time(&value) != -1) { return 0; }
            return (i32)value;
        }""", "initialized"),
        "output_result_ignored": (bindings+"""fn main(i32 argc, char** argv) -> i32 {
            timespec value;
            discard clock_gettime(0, &value);
            return (i32)value.seconds;
        }""", "initialized"),
        "output_null": (bindings+"""fn main(i32 argc, char** argv) -> i32 {
            discard clock_gettime(0, nullptr);
            return 0;
        }""", "null pointer"),
        "wrong_fixed_argument": (bindings+"""fn main(i32 argc, char** argv) -> i32 {
            timespec value;
            discard clock_gettime(1, &value);
            return 0;
        }""", "requires parameter 'clock_id'"),
        "scalar_pointer_input": ("""#["state": {"operation": "scalar"}]
        extern "C" fn opaque(mut i64* result) -> i32;
        fn main(i32 argc, char** argv) -> i32 { return opaque(nullptr); }
        """, "only scalar input values"),
        "output_pointer_record": ("""class record { i64* pointer; };
        #["state": {"operation": "output", "destination": "result"}]
        extern "C" fn opaque(mut record* result);
        fn main(i32 argc, char** argv) -> i32 {
            record value; opaque(&value); return 0;
        }""", "without embedded pointer lifetimes"),
    })

for name, (source, diagnostic) in cases.items():
    with tempfile.TemporaryDirectory(prefix="foreign-output-"+name+"-") as temp:
        path = pathlib.Path(temp)
        (path/"main.cb").write_text(source)
        (path/"cinnabar.yaml").write_text(manifest)
        result = subprocess.run([str(compiler), "--batch", "build", str(path/"cinnabar.yaml"), "app"],
                                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        artifact=path/".build/proof"/("app.exe" if sys.platform=="win32" else "app")
        if diagnostic:
            assert result.returncode != 0 and "CAT1010" in result.stdout and diagnostic in result.stdout, (name,result.stdout)
            assert not artifact.exists(), name
        else:
            assert result.returncode == 0, (name,result.stdout)
            assert subprocess.run([str(artifact)],timeout=10).returncode == 0,name
        print(name,"PASS",flush=True)

# Check the actual library declarations, even on non-Windows builders.
# Native Windows packaging/linking is a separate platform integration test.
windows = pathlib.Path(__file__).resolve().parents[4]/"libs/windows"
with tempfile.TemporaryDirectory(prefix="foreign-output-win32-") as temp:
    path = pathlib.Path(temp)
    for name in ("types.cb", "concurrency.cb"):
        shutil.copyfile(windows/name,path/name)
    (path/"cinnabar.yaml").write_text(manifest)
    (path/"main.cb").write_text("""include "types.cb";
include "concurrency.cb";
import "types.cb";
import "concurrency.cb";
fn main(i32 argc, char** argv) -> i32 {
    win32::FILETIME timestamp;
    win32::GetSystemTimePreciseAsFileTime(&timestamp);
    i64 frequency;
    if (win32::QueryPerformanceFrequency(&frequency) == win32::BOOL::FALSE) { return 0; }
    i64 counter;
    if (win32::QueryPerformanceCounter(&counter) == win32::BOOL::FALSE) { return 0; }
    u32 thread = win32::GetCurrentThreadId();
    discard win32::SwitchToThread();
    if (timestamp.dwLowDateTime == thread && frequency == counter) { return 1; }
    return 0;
}
""")
    result = subprocess.run([str(compiler), "--batch", "check", str(path/"cinnabar.yaml"), "app"],
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
    assert result.returncode == 0,result.stdout
    print("actual_windows_output_and_scalar PASS",flush=True)
