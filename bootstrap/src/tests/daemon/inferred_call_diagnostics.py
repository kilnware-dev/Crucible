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
    ("same_null_not_same_input", """
fn broken(i32* input) -> i32 {
    i32* local = nullptr;
    return *local; // expected primary
}
fn main(i32 argc, char** argv) -> i32 {
    return broken(nullptr);
}
""", "CAT1010", "return *local; // expected primary", False),
    ("local_defect_at_nested_call", helper + """
fn outer(i32* input) -> i32 {
    i32* local = nullptr;
    return read_value(local); // expected primary
}
fn main(i32 argc, char** argv) -> i32 {
    return outer(nullptr);
}
""", "call to read_value does not satisfy inferred requirement", "return read_value(local); // expected primary", True),
    ("conditional_guard_accepts_null", """
fn guarded(i32* input) -> i32 {
    if (input == nullptr) { return 0; }
    return *input;
}
fn main(i32 argc, char** argv) -> i32 {
    return guarded(nullptr);
}
""", None, None, False),
    ("actual_index_requirement", """
fn at(i32* input, usize index) -> i32 {
    return input[index];
}
fn main(i32 argc, char** argv) -> i32 {
    i32[1] source;
    return at(&source[0], 2); // expected primary
}
""", "call to at does not satisfy inferred requirement", "return at(&source[0], 2); // expected primary", True),
    ("local_index_stays_body", """
fn at(i32* input) -> i32 {
    return input[2]; // expected primary
}
fn main(i32 argc, char** argv) -> i32 {
    i32[1] source;
    return at(&source[0]);
}
""", "CAT1010", "return input[2]; // expected primary", False),
    ("callee_cast_stays_body", """
fn cast_bad(i32* input) -> i64 {
    i64* casted = (i64*)input;
    return *casted; // expected primary
}
fn main(i32 argc, char** argv) -> i32 {
    i32 value = 0;
    discard cast_bad(&value);
    return 0;
}
""", "CAT1010", "return *casted; // expected primary", False),

    ("ambiguous_intermediary_stops_forwarding", helper + """
fn middle(i32* first, i32* second) -> i32 {
    return read_value(first); // expected primary
}
fn outer(i32* input) -> i32 {
    return middle(input, input);
}
fn main(i32 argc, char** argv) -> i32 {
    return outer(nullptr);
}
""", "call to read_value does not satisfy inferred requirement", "return read_value(first); // expected primary", True),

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
