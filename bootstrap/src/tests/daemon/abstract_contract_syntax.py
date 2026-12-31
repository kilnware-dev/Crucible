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

system_model = """enum class status : i32 { zero = 0, nonzero = 1 };
extern "system" abstract fn native_status(i32 value) -> status {
    if (value < 0) { raise "negative system argument"; }
    status observed = native_status(value);
    if (observed == status::zero) { return observed; }
    return observed;
}
"""
cases = {
    "system_enum": (system_model + entry("discard native_status(42); return 0;"), None),
    "system_enum_invalid": (system_model + entry("discard native_status(-1); return 0;"), "negative system argument"),
    "system_enum_replaced": (system_model.replace("return observed;\n}","return status::zero;\n}") + entry("discard native_status(42); return 0;"), "must return the observed native result"),
    "intrinsic_abstract": (model.replace('extern "C"','extern "intrinsic"') + entry("return 0;"), "native C or system linkage"),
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
    "external_pointer_load": ('extern "C" abstract fn pointer_call(void** ptr) { void* value = *ptr; pointer_call(ptr); }\n'
                   + entry("return 0;"), "operation is outside the initial proof model"),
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
    assert outcome.returncode == 0, outcome

    # An actual system C symbol demonstrates that the model never replaces
    # or creates a native function body, and that recursion is not emitted.
    if sys.platform.startswith("linux"):
        (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
        (root / "main.cb").write_text(model.replace("native_call", "abs") + entry("return abs(42);"), encoding="utf-8")
        built = subprocess.run([compiler, "--batch", "build", "cinnabar.yaml", "app"], cwd=root, capture_output=True, text=True, timeout=30)
        assert built.returncode == 0, built
        ran = subprocess.run([root / ".build/checked/app"], cwd=root, capture_output=True, timeout=10)
        assert ran.returncode == 42, ran
        # Linux maps the system ABI to the target C convention. Build a
        # real libc symbol with an enum-typed result and observe it once.
        system_native = system_model.replace("native_status", "abs") + entry("discard abs(42); return 0;")
        (root / "main.cb").write_text(system_native, encoding="utf-8")
        built = subprocess.run([compiler, "--batch", "build", "cinnabar.yaml", "app"], cwd=root, capture_output=True, text=True, timeout=30)
        assert built.returncode == 0, built
        ran = subprocess.run([root / ".build/checked/app"], cwd=root, capture_output=True, timeout=10)
        assert ran.returncode == 0, ran
print("PASS scalar abstract native contracts (entry obligations, native observation, fail-closed effects)")
