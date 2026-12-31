"""Proof-only fields belong to opaque handle identities, not native layout."""
from pathlib import Path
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
  app:
    type: executable
    entry: main.cb
"""
classes = """class File_T;
using File = File_T*;
abstract class File {
    bool open;
    bool recording;
}
"""
allocator = """extern "C" abstract fn tmpfile() -> File {
    File file = tmpfile();
    if (file == nullptr) {
        return file;
    }
    file.open = true;
    file.recording = false;
    return file;
}
"""
closer = """extern "C" abstract fn fclose(File file) -> i32 {
    if (file.open == false) {
        raise "File is not open";
    }
    i32 result = fclose(file);
    if (result == 0) {
        file.open = false;
    }
    return result;
}
"""
bindings = classes + allocator + closer
def entry(body):
    return "fn main(i32 argc, char** argv) -> i32 { " + body + " }\n"
first = "File file = tmpfile(); if (file == nullptr) { return 0; } "
close = "i32 result = fclose(file); if (result != 0) { return 0; } "
valid = entry(first + close + "return 42;")
cases = {
    "valid": (bindings + valid, None),
    "alias": (bindings + entry(first + "File alias = file; " + close + "return fclose(alias);"), "File is not open"),
    "unknown": (classes + allocator.replace("file.open = true;", "") + closer + valid, "File is not open"),
    "before_observation": (classes + allocator.replace("file.open = true;", "").replace("File file = tmpfile();",
        "File file = nullptr; file.open = true; file = tmpfile();") + closer + valid, "abstract field requires"),
    "unobserved_effect": (classes + allocator + closer.replace("i32 result = fclose(file);", "file.open = false; i32 result = fclose(file);") + valid,
        "effects require observation"),
    "runtime_field": (bindings + entry(first + "if (file.open) { return 1; } return 0;"), "pointer member access"),
    "aliasing_handles": (bindings + entry(first + "File second = tmpfile(); if (second == nullptr) { return 0; } " + close + "return 42;"),
        "File is not open"),
    "distinct_handles": (bindings + entry(first + "File second = tmpfile(); if (second == nullptr) { return 0; } if (file == second) { return 0; } " + close + "return fclose(second);"), None),
    "shared_representation": ("using File = void*; abstract class File { bool open; } " + entry("return 0;"), "nominal opaque pointer type"),
    "duplicate_field": (classes.replace("bool recording;", "bool open;") + entry("return 0;"), "duplicate abstract field"),
    "duplicate_identity": (classes + "using Other = File; abstract class Other { bool open; } " + entry("return 0;"),
        "cannot share the same opaque type identity"),
}
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for name, (source, expected) in cases.items():
        (root / "main.cb").write_text(source, encoding="utf-8")
        outcome = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "app"],
                                 cwd=root, capture_output=True, text=True, timeout=30)
        output = outcome.stdout + outcome.stderr
        assert (outcome.returncode == 0 if expected is None else outcome.returncode != 0 and expected in output), (name, outcome)
        if name == "alias":
            assert "abstract field fact established here" in output, outcome
    if sys.platform.startswith("linux"):
        (root / "main.cb").write_text(bindings + valid, encoding="utf-8")
        built = subprocess.run([compiler, "--batch", "build", "cinnabar.yaml", "app"], cwd=root,
                               capture_output=True, text=True, timeout=30)
        assert built.returncode == 0, built
        ran = subprocess.run([root / ".build/checked/app"], cwd=root, capture_output=True, timeout=10)
        assert ran.returncode == 42, ran
print("PASS opaque abstract fields, correlated native outcomes and alias invalidation")
