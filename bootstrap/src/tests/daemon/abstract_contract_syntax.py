"""Abstract contracts are native declarations with proof-only bodies.
Until their verifier lowering is available, no model may be emitted or
silently discarded, even when ordinary runtime proofs are disabled.
"""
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
  development:
    optimization: O0
    proofs: false
targets:
  app:
    type: executable
    entry: main.cb
"""
main = "fn main(i32 argc, char** argv) -> i32 { return 0; }\n"
model = """extern "C" abstract fn native_call(i32 value) -> i32 {
    if (value < 0) { raise "negative argument"; }
    i32 result = native_call(value);
    return result;
}
"""
cases = (
    (model + main, "abstract foreign contract requires verifier-only lowering"),
    ('extern "C" fn native_call(i32 value) -> i32;\n' + model + main,
     "abstract foreign contract requires verifier-only lowering"),
    ("abstract #memory memory;\nabstract #memory vulkan;\n" + main,
     "abstract state declarations require the abstract-state verifier"),
    ("abstract class Resource { bool recording; }\n" + main,
     "abstract state declarations require the abstract-state verifier"),
)
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    for source, expected in cases:
        (root / "main.cb").write_text(source, encoding="utf-8")
        for profile in ("checked", "development"):
            (root / "cinnabar.yaml").write_text(manifest.replace("profile: checked", f"profile: {profile}"), encoding="utf-8")
            outcome = subprocess.run(
                [compiler, "--batch", "check", "cinnabar.yaml", "app"],
                cwd=root, capture_output=True, text=True, timeout=30
            )
            assert outcome.returncode != 0 and expected in outcome.stdout + outcome.stderr, outcome
print("PASS abstract contract syntax and fail-closed lowering")
