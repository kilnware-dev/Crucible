"""Focused native abstract parent termination proofs, no runtime execution.

Run with an already built Windows Crucible:
python native_parent_termination.py <crucible.exe>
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
  name: ParentTerminationProof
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
include <clib>;
import <windows>;
import <clib>;

// EXTRA_BINDINGS
extern "system" fn worker(mut void* context) -> u32 {
    mut u32* value = (mut u32*)context;
    *value = 7;
    return 0;
}

fn main(i32 argc, char** argv) -> i32 {
    u32 value = 5;
    u32 id = 0;
    win32::HANDLE handle = win32::CreateThread(nullptr, 0, &worker, &value, 0, &id);
    if (handle == nullptr) { return 0; }
    // ACTION
    return 0;
}
'''

def case(bindings, action):
    return program.replace("// EXTRA_BINDINGS", bindings).replace("// ACTION", action)

cases = [
    ("unconditional-abnormal-parent-termination",
     case("", "clib::abort(); discard value;"), None),
    ("normal-return-still-requires-child-permissions",
     case('extern "C" abstract fn native_scalar() { native_scalar(); }',
          "native_scalar(); value = 9;"), "outstanding child"),
    ("normal-process-cleanup-not-exempt",
     case("", "clib::exit(0);"), "CAT1010"),
    ("nonliteral-cleanup-guard-not-exempt",
     case("""
extern "intrinsic" { fn abstract_observe_termination(bool cleanup); }
fn choose_cleanup() -> bool { return false; }
extern "C" abstract fn disguised_abort() {
    disguised_abort();
    abstract_observe_termination(choose_cleanup());
}
""", "disguised_abort();"), "exclusive calling context"),
    ("conditional-native-termination-not-exempt",
     case("""
extern "intrinsic" { fn abstract_observe_termination(bool cleanup); }
extern "C" abstract fn conditional_abort(bool condition) {
    conditional_abort(condition);
    if (condition) { abstract_observe_termination(false); }
}
""", "conditional_abort(true);"), "exclusive calling context"),
]

with tempfile.TemporaryDirectory(prefix="crucible-parent-termination-") as directory:
    root = pathlib.Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for library in ("windows", "clib", "runtime"):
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
