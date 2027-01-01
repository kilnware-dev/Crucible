"""Focused proof-only witnesses for opaque Win32 ordinal/user-data contracts.

The actual provider source is copied into each temporary executable fixture.
No native call or intentionally invalid program is executed.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
repo = Path(__file__).resolve().parents[4]
manifest = """version: "2026.12"
default_target: app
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
  app:
    type: executable
    entry: main.cb
"""
bindings = '''include "types.cb";
include "window.cb";
include "desktop.cb";
import "types.cb";
import "window.cb";
import "desktop.cb";
'''
def entry(body):
    return bindings + "fn main(i32 argc, char** argv) -> i32 {\n" + body + "\n}\n"

cases = {
    # Two distinct conversions of the same target-width integer have
    # identical bits; a nearby ordinal has different bits.
    "ordinal_identity": (entry("""
        wchar* one = (wchar*)(usize)32512;
        wchar* same = (wchar*)(ptrdiff)32512;
        wchar* other = (wchar*)(usize)32513;
        if (one != same || one == other) { i32* bad = nullptr; return *bad; }
        return 0;
    """), None),
    # Conversion through void* does not change opaque bits, and replacing
    # a local value must not preserve the old representation on a branch.
    "ordinal_cast_and_replace": (entry("""
        wchar* selected = (wchar*)(usize)32512;
        if (argc > 0) { selected = (wchar*)(void*)(wchar*)(usize)32513; }
        if (argc > 0) {
            if (selected != (wchar*)(usize)32513) { i32* bad = nullptr; return *bad; }
        } else {
            if (selected != (wchar*)(usize)32512) { i32* bad = nullptr; return *bad; }
        }
        return 0;
    """), None),
    "ordinal_not_storage": (entry("""
        wchar* token = (wchar*)(usize)32512;
        if (token != (wchar*)(usize)32512) { return 0; }
        discard *token;
        return 0;
    """), "memory access requires a live region"),
    "ordinal_not_array": (entry("""
        wchar* token = (wchar*)(usize)32512;
        discard token + 1;
        return 0;
    """), "pointer offset requires a region"),
    "system_arrow_cursor": (entry("""
        discard win32::LoadCursorW(nullptr, (win32::LPCWSTR)(usize)32512);
        return 0;
    """), None),
    "different_cursor": (entry("""
        discard win32::LoadCursorW(nullptr, (win32::LPCWSTR)(usize)32513);
        return 0;
    """), "only the predefined system arrow cursor is modeled"),
    "opaque_window_query": (entry("""
        discard win32::GetWindowLongPtrW(nullptr, -21);
        return 0;
    """), None),
    "window_query_not_storage": (entry("""
        ptrdiff bits = win32::GetWindowLongPtrW(nullptr, -21);
        i32* pointer = (i32*)bits;
        return *pointer;
    """), "memory access requires a live region"),
    "window_query_other_index": (entry("""
        discard win32::GetWindowLongPtrW(nullptr, -4);
        return 0;
    """), "only the opaque user-data observation is modeled"),
}

with tempfile.TemporaryDirectory(prefix="win32-opaque-ordinal-proof-") as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for filename in ("types.cb", "window.cb", "desktop.cb"):
        (root / filename).write_bytes((repo / "libs/windows" / filename).read_bytes())
    for name, (source, expected) in cases.items():
        (root / "main.cb").write_text(source, encoding="utf-8")
        result = subprocess.run(
            [compiler, "--batch", "check", "cinnabar.yaml", "app"],
            cwd=root, text=True, capture_output=True, timeout=60)
        output = result.stdout + result.stderr
        if expected is None:
            assert result.returncode == 0, (name, output)
        else:
            assert result.returncode != 0 and "CAT1010" in output and expected in output, (name, output)
        print(name, "PASS", flush=True)
