"""Focused semantic-only checks for the actual desktop callback depth pin.

No native target is executed. Run with an immutable PC compiler:
python desktop_callback_pin_proofs.py <crucible.exe>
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
  name: DesktopCallbackPinProof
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
  app:
    type: executable
    entry: app.cb
"""

cases = [
    ("nested-pin-active-until-final-release", r'''include <clib>;
include "callback_pin.cb";
import "callback_pin.cb";
class MockState {
    u32 depth;
    fn active(this) -> bool { return this.depth != 0; }
    fn pin(mut this) -> std::desktop::callback_pin {
        return std::desktop::callback_pin(@this.depth);
    }
}
fn main(i32 argc, char** argv) -> i32 {
    MockState state;
    if (state.active()) { mut i32* bad = nullptr; discard *bad; }
    {
        std::desktop::callback_pin outer = @state.pin();
        if (!state.active()) { mut i32* bad = nullptr; discard *bad; }
        {
            std::desktop::callback_pin inner = @state.pin();
            if (!state.active()) { mut i32* bad = nullptr; discard *bad; }
        }
        if (!state.active()) { mut i32* bad = nullptr; discard *bad; }
    }
    if (state.active()) { mut i32* bad = nullptr; discard *bad; }
    return 0;
}
''', None),
    ("exact-depth-balanced", r'''include <clib>;
include "callback_pin.cb";
import "callback_pin.cb";
fn main(i32 argc, char** argv) -> i32 {
    u32 depth = 0;
    {
        std::desktop::callback_pin outer(@depth);
        if (depth != 1) { mut i32* bad = nullptr; discard *bad; }
        {
            std::desktop::callback_pin inner(@depth);
            if (depth != 2) { mut i32* bad = nullptr; discard *bad; }
        }
        if (depth != 1) { mut i32* bad = nullptr; discard *bad; }
    }
    if (depth != 0) { mut i32* bad = nullptr; discard *bad; }
    return 0;
}
''', None),
    ("overflow-terminates-before-wrap", r'''include <clib>;
include "callback_pin.cb";
import "callback_pin.cb";
fn main(i32 argc, char** argv) -> i32 {
    u32 depth = (u32)0xffffffff;
    std::desktop::callback_pin overflow(@depth);
    mut i32* bad = nullptr;
    discard *bad;
    return 0;
}
''', None),
    ("underflow-terminates-before-wrap", r'''include <clib>;
include "callback_pin.cb";
import "callback_pin.cb";
fn main(i32 argc, char** argv) -> i32 {
    u32 depth = 0;
    {
        std::desktop::callback_pin pin(@depth);
        depth = 0;
    }
    mut i32* bad = nullptr;
    discard *bad;
    return 0;
}
''', None),
    ("pin-cannot-outlive-counter", r'''include <clib>;
include "callback_pin.cb";
import "callback_pin.cb";
fn bad_pin() -> std::desktop::callback_pin {
    u32 depth = 0;
    return std::desktop::callback_pin(@depth);
}
fn main(i32 argc, char** argv) -> i32 {
    std::desktop::callback_pin escaped = bad_pin();
    return 0;
}
''', "CAT1010"),
]

with tempfile.TemporaryDirectory(prefix="crucible-desktop-callback-pin-") as directory:
    root = pathlib.Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    shutil.copyfile(source / "libs/std/platform/win32/desktop/callback_pin.cb", root / "callback_pin.cb")
    for library in ("clib", "runtime"):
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
