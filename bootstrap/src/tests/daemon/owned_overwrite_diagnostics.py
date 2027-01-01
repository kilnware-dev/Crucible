"""Check-only ownership diagnostics: exact source line and no false swap rejection."""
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
bindings = """
abstract #memory heap;
extern "C" abstract fn malloc(usize size) -> mut void* {
    mut void* ptr = malloc(size);
    if (ptr != nullptr) { heap += { ptr, size, 16 }; }
    return ptr;
}
extern "C" abstract fn free(mut void* ptr) {
    free(ptr);
    if (ptr != nullptr) { heap -= ptr; }
}
#["state": {"operation": "terminate"}]
extern "C" fn abort();
"""
prefix = """
fn main(i32 argc, char** argv) -> i32 {
    mut void* p = malloc(4);
    if (p == nullptr) { return 0; }
    mut void* q = malloc(4);
    if (q == nullptr) { free(p); return 0; }
"""
suffix = """
    free(p);
    free(q);
    return 0;
}
"""
unchecked = """
fn main(i32 argc, char** argv) -> i32 {
    mut void* p = malloc(64);
    mut void* q = malloc(64);
    if (argc == 2) {
        mut void* tmp = p;
        q = tmp; // causal assignment
    }
    free(p);
    free(q); // expected primary
    return 0;
}
"""
cases = [
    ("unchecked_valid_swap", unchecked.replace("        q = tmp;", "        p = q;\n        q = tmp;"), None, None),
    ("unchecked_missing_swap", unchecked, "CAT1010", None),
    ("forced_null_alias_release", unchecked.replace("    if (argc == 2) {",
        "    if (p == nullptr) { free(q); return 0; }\n"
        "    if (q != nullptr) { free(p); free(q); return 0; }\n"
        "    if (argc == 2) {"),
        "release requires a live owned resource", "free(q); // expected primary"),
    ("valid_swap", prefix + """
    if (argc == 2) {
        mut void* tmp = p;
        p = q;
        q = tmp;
    }
""" + suffix, None, None),
    ("lost_owner", prefix + """
    if (argc == 2) {
        mut void* tmp = p;
        q = tmp; // expected primary
    }
""" + suffix, "assignment overwrites the last tracked address", "q = tmp; // expected primary"),
    ("retained_alias", prefix + """
    mut void* retained = q;
    q = p;
    free(retained);
    free(q);
    return 0;
}
""", None, None),
    ("null_overwrite", prefix + """
    free(q);
    q = nullptr;
""" + suffix, None, None),
    ("abort_after_overwrite", prefix + """
    q = p;
    abort();
    return 0;
}
""", None, None),
    ("actual_duplicate_free", prefix + """
    free(p);
    free(q);
    free(p); // expected primary
    return 0;
}
""", "release requires a live resource", "free(p); // expected primary"),
    ("confirmed_leak_without_duplicate", prefix + """
    q = nullptr; // expected primary
    free(p);
    return 0;
}
""", "assignment overwrites the last tracked address", "q = nullptr; // expected primary"),
]
with tempfile.TemporaryDirectory(prefix="owned-overwrite-diagnostics-") as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for name, body, expected, marked in cases:
        source = bindings + body
        (root / "main.cb").write_text(source, encoding="utf-8")
        result = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "app"],
                            cwd=root, text=True, capture_output=True, timeout=60)
        output = result.stdout + result.stderr
        if expected is None:
            assert result.returncode == 0, (name, output)
        else:
            assert result.returncode != 0 and "CAT1010" in output and expected in output, (name, output)
            if name == "unchecked_missing_swap":
                if "assignment overwrites the last tracked address" in output:
                    marked = "q = tmp; // causal assignment"
                    assert "release attempts to free the replacement address again" in output, (name, output)
                else:
                    marked = "free(q); // expected primary"
                    assert "release requires a live owned resource" in output, (name, output)
                    assert "assignment makes this pointer refer to an allocation already referenced" in output, (name, output)
            line = next(i for i, text in enumerate(source.splitlines(),1) if marked in text)
            assert re.search(r"main\.cb\(" + str(line) + r",\d+\): error CAT1010", output), (name, line, output)
            if name == "forced_null_alias_release":
                assert "assignment makes this pointer refer to an allocation already referenced" in output, (name, output)
                assert "release a shared allocation only once" in output, (name, output)

        print(name, "PASS", flush=True)
