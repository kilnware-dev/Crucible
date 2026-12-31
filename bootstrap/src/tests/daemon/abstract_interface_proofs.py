"""Reparse foreign abstract models from source-backed interfaces."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
manifest = """version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
"""
model = """export namespace bindings {
    extern abstract #memory memory;
    extern "C" abstract fn malloc(usize size) -> mut void* {
        mut void* ptr = malloc(size);
        if (ptr == nullptr) { return ptr; }
        memory += { ptr, size, 4 };
        return ptr;
    }
    extern "C" abstract fn free(mut void* ptr) {
        free(ptr);
        if (ptr == nullptr) { return; }
        memory -= ptr;
    }
}
"""
valid = """include <bindings>;
import <bindings>;
fn main(i32 argc, char** argv) -> i32 {
    mut i32* ptr = (mut i32*)bindings::malloc(4);
    if (ptr == nullptr) { return 0; }
    new i32(42) @ (ptr);
    i32 value = *ptr;
    discard $*ptr;
    bindings::free(ptr);
    return value;
}
"""
def run(root, command, target):
    return subprocess.run([compiler, "--batch", command, "cinnabar.yaml", target],
                          cwd=root, capture_output=True, text=True, timeout=60)

with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    producer = root / "producer"
    producer.mkdir()
    (producer / "main.cb").write_text('include "runtime.cb"; include "model.cb"; module bindings { import "model.cb"; }')
    (producer / "runtime.cb").write_text('namespace bindings { abstract #memory memory; }')
    (producer / "model.cb").write_text(model)
    (producer / "cinnabar.yaml").write_text(manifest + "  bindings:\n    type: interface\n    entry: main.cb\n")
    result = run(producer, "build", "bindings")
    assert result.returncode == 0, result
    interface = producer / ".build/checked/bindings.cbi"
    assert interface.exists(), interface
    assert "abstract #memory memory" in interface.read_text()
    consumer = root / "consumer"
    consumer.mkdir()
    (consumer / "cinnabar.yaml").write_text(manifest + "  app:\n    type: executable\n    entry: main.cb\n    library-paths:\n      - " + json.dumps(interface.parent.as_posix()) + "\n")
    for name, source, error in [
        ("valid", valid, None),
        ("stale", valid.replace("return value;", "return *ptr;"), "lifetime"),
        ("double_free", valid.replace("return value;", "bindings::free(ptr); return value;"), "release requires a live resource"),
    ]:
        (consumer / "main.cb").write_text(source)
        result = run(consumer, "check", "app")
        assert (result.returncode == 0 if error is None else result.returncode != 0 and error in result.stdout + result.stderr), (name, result)
    (consumer / "main.cb").write_text(valid)
    result = run(consumer, "build", "app")
    assert result.returncode == 0, result
    binary = consumer / ".build/checked" / ("app.exe" if sys.platform == "win32" else "app")
    assert subprocess.run([binary], timeout=10).returncode == 42
print("PASS source-backed abstract foreign model across CBI")
