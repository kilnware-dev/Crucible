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

def library(root, source, kind="static"):
    (root / "cinnabar.yaml").write_text(manifest.replace("type: static", "type: " + kind))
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
profiles:
  debug:
    optimization: O0
    proofs: false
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
    "unbounded_signed": ('''
mut i32 counter = 0;
export fn next() -> i32 { counter = counter + 1; return counter; }
''', "signed arithmetic requires proof that its result is representable"),
    "initial_value_is_not_invariant": ('''
mut i32 counter = 1;
export fn reset() { counter = 0; }
export fn inverse() -> i32 { return 100 / counter; }
''', "division requires a proven nonzero divisor"),
    "native_entry": ('''
mut i32 counter = 0;
export extern "C" fn current() -> i32 { return counter; }
''', "needs a verified external interference contract"),
    "foreign_reentry": ('''
extern "C" fn opaque();
mut i32 counter = 0;
export fn current() -> i32 { opaque(); return counter; }
''', "requires a verified foreign interference contract"),
    "foreign_storage": ('''
extern "C" mut i32 counter;
export fn current() -> i32 { return counter; }
''', "foreign or imported global needs a verified storage and interference contract"),
    "mutable_escape": ('''
mut i32 counter = 0;
export fn address() -> mut i32* { return &counter; }
''', "cannot export a global address"),
    "parameter_alias": ('''
mut i32 counter = 0;
export fn update(mut i32& value) { counter = value; value = 7; }
''', "requires value parameters without external aliases"),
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

for kind in ("static", "shared"):
    with tempfile.TemporaryDirectory(prefix=f"crucible-library-scalar-{kind}-") as directory:
        root = pathlib.Path(directory)
        result = library(root, '''
mut u32 wrapping_counter = 0;
mut i32 guarded_counter = 0;
fn add() { wrapping_counter += 1; }
export fn increment() -> u32 { add(); return wrapping_counter; }
export fn current() -> u32 { return wrapping_counter; }
export fn reset() { guarded_counter = 0; }
export fn guarded_increment() -> i32 {
    if (guarded_counter < 2147483647) { guarded_counter += 1; }
    return guarded_counter;
}
''', kind)
        assert result.returncode == 0, (kind, result.stdout, result.stderr)
        descriptor = root / ".build/debug/state_lib.cbi"
        assert descriptor.is_file()
        assert "STATE-SCALAR-1" not in descriptor.read_text()
        # The producer's sequential transition proof is not an unrestricted
        # interface assertion. A proof-enabled consumer must not silently
        # acquire permission to invoke it from an unknown execution context.
        consumer = '''version: "2026.12"
project:
  name: MutableLibraryGlobalsConsumer
default_target: app
output-directory: consumer-build
profiles:
  debug:
    optimization: O0
    proofs: true
providers:
  - type: directory
    path: .build/debug
targets:
  app:
    entry: app.cb
'''
        (root / "consumer.yaml").write_text(consumer)
        (root / "app.cb").write_text('''
include <state_lib>;
import <state_lib>;
fn main(i32 argc, char** argv) -> i32 {
    if (increment() != 1) { return 1; }
    if (increment() != 2) { return 2; }
    if (current() != 2) { return 3; }
    reset();
    if (guarded_increment() != 1) { return 4; }
    if (guarded_increment() != 2) { return 5; }
    return 0;
}
''')
        result = build(root, "app", "consumer.yaml")
        assert result.returncode == 1 and "CAT1010" in result.stdout, (kind, result.stdout, result.stderr)
        (root / "consumer.yaml").write_text(consumer.replace("proofs: true", "proofs: false"))
        result = build(root, "app", "consumer.yaml")
        assert result.returncode == 0, (kind, result.stdout, result.stderr)
        exe = root / "consumer-build/debug/app"
        if sys.platform == "win32":
            exe = exe.with_suffix(".exe")
        native = subprocess.run([str(exe)], cwd=root, capture_output=True, timeout=10)
        assert native.returncode == 0, (kind, native.stdout, native.stderr)
        print(f"PASS initialized scalar invariant: guarded signed and wrapping unsigned {kind} transitions, native repeated calls, unsupported CBI consumer rejected")
