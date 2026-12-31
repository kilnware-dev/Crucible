"""Check-only caller attribution: exact inferred predicate, propagation, internal defects."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve(strict=True)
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
helper = """
fn read_value(i32* input) -> i32 {
    return *input;
}
"""
cases = [
    ("direct_caller", helper + """
fn main(i32 argc, char** argv) -> i32 {
    i32* bad = nullptr;
    return read_value(bad); // expected primary
}
""", "call to read_value does not satisfy inferred requirement", "return read_value(bad); // expected primary", True),
    ("forwarded_requirement", helper + """
fn forward(i32* input) -> i32 {
    return read_value(input);
}
fn main(i32 argc, char** argv) -> i32 {
    i32* bad = nullptr;
    return forward(bad); // expected primary
}
""", "call to forward does not satisfy inferred requirement", "return forward(bad); // expected primary", True),
    ("valid_call", helper + """
fn main(i32 argc, char** argv) -> i32 {
    i32 value = 0;
    return read_value(&value);
}
""", None, None, False),
    ("internal_defect", """
fn broken(i32 input) -> i32 {
    i32* bad = nullptr;
    return *bad; // expected primary
}
fn main(i32 argc, char** argv) -> i32 {
    return broken(argc);
}
""", "CAT1010", "return *bad; // expected primary", False),
]
with tempfile.TemporaryDirectory(prefix="inferred-call-diag-") as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for name, source, expected, marked, requirement in cases:
        (root / "main.cb").write_text(source, encoding="utf-8")
        result = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "app"],
                            cwd=root, text=True, capture_output=True, timeout=60)
        output = result.stdout + result.stderr
        if expected is None:
            assert result.returncode == 0, (name, output)
        else:
            assert result.returncode != 0 and "CAT1010" in output and expected in output, (name, output)
            line = next(i for i, text in enumerate(source.splitlines(),1) if marked in text)
            assert re.search(r"main\.cb\(" + str(line) + r",\d+\): error CAT1010", output), (name, line, output)
            if requirement:
                assert "requirement originates here:" in output and "Establish before this call:" in output, (name, output)
            else:
                assert "does not satisfy inferred requirement" not in output, (name, output)
        print(name, "PASS", flush=True)
