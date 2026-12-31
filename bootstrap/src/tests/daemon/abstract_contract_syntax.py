"""A native function is declared once; its abstract body is verifier-only."""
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
model = """extern "C" abstract fn native_call(i32 value) -> i32 {
    if (value < 0) { raise "negative argument"; }
    i32 result = native_call(value);
    return result;
}
"""
def entry(body):
    return "fn main(i32 argc, char** argv) -> i32 { " + body + " }\n"

cases = {
    "valid": (model + entry("return native_call(42);"), None),
    "guarded": (model + entry("if (argc < 0) { return 0; } return native_call(argc);"), None),
    "invalid": (model + entry("return native_call(-1);"), "negative argument"),
    "unproved": (model + entry("i32 value = -1; if (argc == 1) { value = 1; } return native_call(value);"), "negative argument"),
    "missing_observation": (model.replace("i32 result = native_call(value);", "i32 result = value;")
                            + entry("return native_call(42);"), "without observing its native call"),
    "twice": (model.replace("return result;", "return native_call(value);")
              + entry("return native_call(42);"), "exactly one observation"),
    "different_input": (model.replace("native_call(value);", "native_call(value + 1);")
                        + entry("return native_call(42);"), "observes different arguments"),
    "replaced_result": (model.replace("return result;", "return 0;")
                        + entry("return native_call(42);"), "must return the observed native result"),
    "post_raise": (model.replace("return result;", 'if (result < 0) { raise "negative result"; } return result;')
                   + entry("return native_call(42);"), "negative result"),
    "duplicate": ('extern "C" fn native_call(i32 value) -> i32;\n' + model + entry("return 0;"),
                  "must be the single declaration"),
    "non_scalar": ('extern "C" abstract fn pointer_call(void** ptr) { pointer_call(ptr); }\n'
                   + entry("return 0;"), "supports scalar values and single pointers only"),
    "other_native": ('extern "C" fn unrelated(i32 value) -> i32;\n'
                     + model.replace("i32 result = native_call(value);", "i32 result = unrelated(value);")
                     + entry("return native_call(42);"), "outside the initial proof model"),
    "composed_requirements": ("fn positive(i32 value) -> bool { return value > 0; }\n"
                            "fn admissible(i32 value) -> bool { return positive(value) && value < 100; }\n"
                            + model.replace("value < 0", "!admissible(value)") + entry("return native_call(42);"), None),
    "composed_rejection": ("fn positive(i32 value) -> bool { return value > 0; }\n"
                         + model.replace("value < 0", "!positive(value)") + entry("return native_call(0);"), "negative argument"),
    "transitive_native_helper": ("extern \"C\" fn other(i32 value) -> i32;\n"
                                "fn helper(i32 value) -> i32 { return other(value); }\n"
                                + model.replace("value < 0", "helper(value) < 0") + entry("return native_call(42);"), "closed scalar function"),
    "infinite_model": (model.replace("i32 result = native_call(value);", "while (true) {} i32 result = native_call(value);")
                       + entry("return native_call(42);"), "finite acyclic control flow"),
    "memory_declaration": ("abstract #memory memory;\nabstract #memory vulkan;\n" + entry("return 0;"),
                           None),
    "abstract_class": ("abstract class Resource { bool recording; }\n" + entry("return 0;"),
                       "abstract class must name an existing nominal opaque pointer type"),
}
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for name, (source, expected) in cases.items():
        (root / "main.cb").write_text(source, encoding="utf-8")
        outcome = subprocess.run(
            [compiler, "--batch", "check", "cinnabar.yaml", "app"],
            cwd=root, capture_output=True, text=True, timeout=30
        )
        output = outcome.stdout + outcome.stderr
        assert (outcome.returncode == 0 if expected is None else outcome.returncode != 0 and expected in output), (name, outcome)
    (root / "cinnabar.yaml").write_text(manifest.replace("profile: checked", "profile: development"), encoding="utf-8")
    (root / "main.cb").write_text(model + entry("return native_call(42);"), encoding="utf-8")
    outcome = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "app"], cwd=root,
                             capture_output=True, text=True, timeout=30)
    assert outcome.returncode != 0 and "proofs enabled" in outcome.stdout + outcome.stderr, outcome

    # An actual system C symbol demonstrates that the model never replaces
    # or creates a native function body, and that recursion is not emitted.
    if sys.platform.startswith("linux"):
        (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
        (root / "main.cb").write_text(model.replace("native_call", "abs") + entry("return abs(42);"), encoding="utf-8")
        built = subprocess.run([compiler, "--batch", "build", "cinnabar.yaml", "app"], cwd=root, capture_output=True, text=True, timeout=30)
        assert built.returncode == 0, built
        ran = subprocess.run([root / ".build/checked/app"], cwd=root, capture_output=True, timeout=10)
        assert ran.returncode == 42, ran
print("PASS scalar abstract native contracts (entry obligations, native observation, fail-closed effects)")
