"""Focused Windows checks for a restricted OS-probed RECT snapshot.

No target program is executed. Run with the selected PC compiler:
python desktop_snapshot_proofs.py <crucible.exe>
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
  name: DesktopSnapshotProof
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
program = r'''include <windows>;
import <windows>;
fn main(i32 argc, char** argv) -> i32 {
    // Opaque address bits intentionally carry no Cinnabar storage proof.
    void* opaque_address = (void*)(ptrdiff)argc;
    win32::desktop_rect result;
    usize copied = 0;
    if (win32::ReadProcessMemory(win32::GetCurrentProcess(), opaque_address,
            &result, #sizeof(win32::desktop_rect), &copied) == win32::BOOL::FALSE) { return 0; }
    if (copied != #sizeof(win32::desktop_rect)) { return 0; }
    return result.left;
}
'''

token_program = r'''include <windows>;
import <windows>;
class Payload { i32 value; }
fn main(i32 argc, char** argv) -> i32 {
    Payload expected;
    expected.value = 5;
    mut Payload* matched = win32::match_desktop_create_parameter<Payload>((win32::LPARAM)(ptrdiff)argc, @expected);
    if (matched == nullptr) { return 0; }
    matched->value = 7;
    return expected.value;
}
'''
stale_token = r'''include <windows>;
import <windows>;
class Payload { i32 value; }
fn main(i32 argc, char** argv) -> i32 {
    mut Payload* matched = nullptr;
    {
        Payload expected;
        expected.value = 5;
        matched = win32::match_desktop_create_parameter<Payload>((win32::LPARAM)(ptrdiff)argc, @expected);
    }
    if (matched == nullptr) { return 0; }
    return matched->value;
}
'''
missing_expected = r'''include <windows>;
import <windows>;
class Payload { i32 value; }
fn main(i32 argc, char** argv) -> i32 {
    mut Payload* missing = nullptr;
    mut Payload* matched = win32::match_desktop_create_parameter<Payload>((win32::LPARAM)(ptrdiff)argc, @*missing);
    if (matched == nullptr) { return 0; }
    return matched->value;
}
'''
invented_pointer = r'''include <windows>;
import <windows>;
class Payload { i32 value; }
fn main(i32 argc, char** argv) -> i32 {
    win32::desktop_rect snapshot;
    usize copied = 0;
    if (win32::ReadProcessMemory(win32::GetCurrentProcess(), (void*)(ptrdiff)argc,
            &snapshot, #sizeof(usize), &copied) == win32::BOOL::FALSE || copied != #sizeof(usize)) { return 0; }
    u64 token = (u64)(u32)snapshot.left;
    if (#sizeof(usize) == 8) { token = token | ((u64)(u32)snapshot.top << 32); }
    // A native scalar value is not proof of any constructed object.
    mut Payload* invented = (mut Payload*)(usize)token;
    return invented->value;
}
'''

cases = [
    ("complete-opaque-rect", program, None),
    ("wrong-process-rejected", program.replace("win32::GetCurrentProcess()", "nullptr"), "only an exact self-process RECT snapshot"),
    ("partial-request-rejected", program.replace("&result, #sizeof(win32::desktop_rect),", "&result, #sizeof(win32::desktop_rect) - 1,"), "only an exact self-process RECT snapshot"),
    ("unchecked-failure-rejected", program.replace("== win32::BOOL::FALSE) { return 0; }", "== win32::BOOL::FALSE) { return result.left; }"), "CAT1010"),
    ("source-provenance-not-invented", program.replace("return result.left;", "return *((i32*)opaque_address);"), "CAT1010"),
    ("creation-token-preserves-expected-identity", token_program, None),
    ("creation-token-does-not-extend-lifetime", stale_token, "CAT1010"),
    ("creation-token-requires-live-expected", missing_expected, "CAT1010"),
    ("raw-creation-token-does-not-mint-pointer", invented_pointer, "CAT1010"),
]

if len(sys.argv) > 2 and sys.argv[2] == "--token-only":
    cases = cases[-4:]

with tempfile.TemporaryDirectory(prefix="crucible-desktop-snapshot-") as directory:
    root = pathlib.Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for library in ("windows", "clib"):
        shutil.copytree(source / "libs" / library, root / "libs" / library)
    for name, body, diagnostic in cases:
        (root / "app.cb").write_text(body, encoding="utf-8")
        result = subprocess.run(
            [str(exe), "--batch", "check", str(root / "cinnabar.yaml"), "app"],
            cwd=root, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60,
        )
        output = result.stdout + result.stderr
        print(name, "exit", result.returncode, flush=True)
        if diagnostic:
            assert result.returncode == 1 and diagnostic in output, output
        else:
            assert result.returncode == 0, output
