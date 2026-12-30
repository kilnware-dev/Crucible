"""Static-library proof roots must not replay initialization on every call."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()

manifest = '''version: "2026.12"
project:
  name: LibraryGlobals
default_target: state_lib
profiles:
  debug:
    optimization: O0
    proofs: true
targets:
  state_lib:
    type: static
    entry: library.cb
'''

def build(root, target, manifest_name="cinnabar.yaml"):
    return subprocess.run(
        [str(compiler), "--batch", "build", manifest_name, target],
        cwd=root, capture_output=True, text=True, timeout=60,
    )

def library(root, source):
    (root / "cinnabar.yaml").write_text(manifest)
    (root / "library.cb").write_text('module state_lib { include "definitions.cb"; import "definitions.cb"; }')
    (root / "definitions.cb").write_text(source)
    return build(root, "state_lib")

with tempfile.TemporaryDirectory(prefix="crucible-library-globals-") as directory:
    root = pathlib.Path(directory)
    result = library(root, '''
const i32 first = 41;
const i32 second = first + 1;
export fn answer() -> i32 { return second; }
''')
    assert result.returncode == 0, (result.stdout, result.stderr)
    assert (root / ".build/debug/state_lib.cbi").is_file()
    # Consume the exact checked producer artifact from a separate manifest.
    # This producer-local proof is not an imported global-state contract.
    (root / "consumer.yaml").write_text('''version: "2026.12"
project:
  name: LibraryGlobalsConsumer
default_target: app
output-directory: consumer-build
providers:
  - type: directory
    path: .build/debug
targets:
  app:
    entry: app.cb
''')
    (root / "app.cb").write_text('''
include <state_lib>;
import <state_lib>;
fn main(i32 argc, char** argv) -> i32 { return answer() - 42; }
''')
    result = build(root, "app", "consumer.yaml")
    assert result.returncode == 0, (result.stdout, result.stderr)
    exe = root / "consumer-build/debug/app"
    if sys.platform == "win32":
        exe = exe.with_suffix(".exe")
    native = subprocess.run([str(exe)], cwd=root, capture_output=True, timeout=10)
    assert native.returncode == 0, (native.stdout, native.stderr)
    print("PASS library initialization establishes immutable value and native consumer observes it")

cases = {
    "mutable": ('''
mut i32 counter = 0;
export fn next() -> i32 { counter = counter + 1; return counter; }
''', "independent library entry requires a verified immutable global"),
    "escaped": ('''
const i32 value = 7;
export fn address() -> i32* { return &value; }
''', "cannot export a global address"),
    "uninitialized": ('''
const i32 earlier = later;
const i32 later = 7;
export fn answer() -> i32 { return earlier; }
''', "program object is not yet initialized"),
}
for name, (source, message) in cases.items():
    with tempfile.TemporaryDirectory(prefix=f"crucible-library-global-{name}-") as directory:
        root = pathlib.Path(directory)
        result = library(root, source)
        assert result.returncode == 1 and "CAT1010" in result.stdout and message in result.stdout, (
            name, result.returncode, result.stdout, result.stderr,
        )
        assert not (root / ".build/debug/state_lib.cbi").exists()
        print(f"PASS rejected {name} library state without invented initialization/ownership")
