"""Focused proof checks for a compiler-generated Win32 system lambda entry.

No generated application is executed. Run explicitly with an already built
Windows Crucible: python native_system_lambda.py <crucible.exe>.
"""
import pathlib
import shutil
import subprocess
import sys
import tempfile

exe = pathlib.Path(sys.argv[1]).resolve()
source = pathlib.Path(__file__).resolve().parents[4]
manifest = """version: "2026.12"
project:
  name: NativeCallbackProof
default_target: app
defaults:
  platform: windows
  profile: debug
platforms:
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:
  debug:
    optimization: O0
    proofs: true
targets:
  clib:
    type: interface
    entry: libs/clib/main.cb
  windows:
    type: static
    entry: libs/windows/main.cb
  app:
    type: executable
    entry: app.cb
"""

direct = r'''
fn main(i32 argc, char** argv) -> i32 {
    var callback = [](mut void* context) -> u32 { return 7; };
    (fn(mut void*) -> u32)* ordinary = callback;
    (extern "system" fn(mut void*) -> u32)* system_entry = callback;
    if (ordinary(nullptr) != 7 || system_entry(nullptr) != 7) { return 1; }
    return 0;
}
'''

capture = r'''
fn main(i32 argc, char** argv) -> i32 {
    u32 value = 7;
    (extern "system" fn(mut void*) -> u32)* system_entry =
        [value](mut void* context) -> u32 { return value; };
    return (i32)system_entry(nullptr);
}
'''

signature = r'''
fn main(i32 argc, char** argv) -> i32 {
    (extern "system" fn(mut void*) -> i32)* system_entry =
        [](mut void* context) -> i32 { return 7; };
    return system_entry(nullptr);
}
'''

spawn = r'''
include <windows>;
import <windows>;

// Existing checked abnormal process termination binding isolates the
// spawn/callback proof from the separate abstract-clib abort gate.
#["state": {"operation": "terminate"}]
extern "C" fn abort();

fn main(i32 argc, char** argv) -> i32 {
    u32 value = 5;
    u32 id = 0;
    win32::HANDLE handle = win32::CreateThread(nullptr, 0,
        [] template<typename context_t>(mut context_t* context) -> u32 {
            mut u32* value = (mut u32*)context;
            *value = 7;
            return 0;
        }, &value, 0, &id);
    if (handle == nullptr) { return 1; }
    // PARENT_ACCESS
    if (win32::WaitForSingleObject(handle, win32::INFINITE) != win32::WAIT_OBJECT_0) {
        abort();
    }
    if (win32::CloseHandle(handle) == win32::BOOL::FALSE) { abort(); }
    return (i32)value;
}
'''

escape = r'''
extern "system" fn unknown_native_receiver((extern "system" fn(mut void*) -> u32)* callback);
fn main(i32 argc, char** argv) -> i32 {
    unknown_native_receiver(
        [] template<typename context_t>(mut context_t* context) -> u32 {
            *(mut u32*)context = 7;
            return 0;
        });
    return 0;
}
'''

cases = [
    ("ordinary-and-system-separate", direct, True, None),
    ("captured-system-rejected", capture, False, "captureless lambda"),
    ("unsupported-system-signature-rejected", signature, False, "captureless lambda"),
    ("spawn-context-and-join", spawn, True, None),
    ("spawn-parent-alias-rejected", spawn.replace("// PARENT_ACCESS", "value = 9;"), False, "CAT1010"),
    ("unmodeled-native-escape-rejected", escape, False, "CAT1010"),
]

with tempfile.TemporaryDirectory(prefix="crucible-system-lambda-") as directory:
    root = pathlib.Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for library in ("windows", "clib", "runtime"):
        shutil.copytree(source / "libs" / library, root / "libs" / library)
    for name, body, valid, diagnostic in cases:
        (root / "app.cb").write_text(body, encoding="utf-8")
        result = subprocess.run(
            [str(exe), "--batch", "check", str(root / "cinnabar.yaml"), "app"],
            cwd=root, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60,
        )
        output = result.stdout + result.stderr
        print(name, "exit", result.returncode, flush=True)
        if valid:
            assert result.returncode == 0, output
        else:
            assert result.returncode == 1 and diagnostic in output, output
