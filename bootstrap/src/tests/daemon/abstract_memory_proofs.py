"""Memory effects are generic proof-only operations on independently declared spaces."""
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
spaces = """abstract #memory memory;
abstract #memory other;
"""
allocator = """extern "C" abstract fn malloc(usize size) -> mut void* {
    mut void* ptr = malloc(size);
    if (ptr == nullptr) {
        return ptr;
    }
    memory += { ptr, size };
    return ptr;
}
"""
releaser = """extern "C" abstract fn free(mut void* ptr) {
    free(ptr);
    if (ptr == nullptr) {
        return;
    }
    memory -= ptr;
}
"""
bindings = spaces + allocator + releaser
def entry(body):
    return "fn main(i32 argc, char** argv) -> i32 { " + body + " }\n"

acquire = "mut u08* ptr = (mut u08*)malloc(1); if (ptr == nullptr) { return 0; } "
initialize = "new u08(42) @ (ptr); "
release = "discard $*ptr; free(ptr); "
valid = entry(acquire + initialize + "i32 result = (i32)*ptr; " + release + "return result;")
cases = {
    "valid": (bindings + valid, None),
    "aligned": (spaces + allocator.replace("memory += { ptr, size };", "memory += { ptr, size, 4 };")
                + releaser + entry("mut i32* ptr = (mut i32*)malloc(4); if (ptr == nullptr) { return 0; } "
                    "new i32(42) @ (ptr); i32 result = *ptr; discard $*ptr; free(ptr); return result;"), None),
    "bad_alignment": (spaces + allocator.replace("memory += { ptr, size };", "memory += { ptr, size, 3 };")
                       + releaser + entry("mut void* ptr = malloc(4); free(ptr); return 0;"), "positive power of two"),
    "zero_alignment": (spaces + allocator.replace("memory += { ptr, size };", "memory += { ptr, size, 0 };")
                        + releaser + entry("mut void* ptr = malloc(4); free(ptr); return 0;"), "positive power of two"),
    "zero": (bindings + entry("mut void* ptr = malloc(0); free(ptr); return 0;"), None),
    "double_free": (bindings + entry(acquire + "free(ptr); free(ptr); return 0;"), "release requires a live resource"),
    "wrong_space": (spaces + allocator + releaser.replace("memory -= ptr;", "other -= ptr;")
                    + entry(acquire + "free(ptr); return 0;"), "release requires abstract memory other provenance"),
    "zero_access": (bindings + entry(acquire.replace("malloc(1)", "malloc(0)") + initialize + "return 0;"), "placement lacks the required typed backing range"),
    "live_object_release": (bindings + entry(acquire + initialize + "free(ptr); return 0;"), "discard byte lifetimes"),
    "stale": (bindings + entry(acquire + initialize + release + "return (i32)*ptr;"), "lifetime"),
    "unclaimed": (spaces + allocator.replace("memory += { ptr, size };", "") + releaser
                  + entry(acquire + initialize + "return 0;"), "explicitly established backing storage"),
    "unguarded": (spaces + allocator.replace("if (ptr == nullptr) {\n        return ptr;\n    }", "")
                  + releaser + entry("mut void* ptr = malloc(1); free(ptr); return 0;"), "non-null observed address"),
    "duplicate_add": (spaces + allocator.replace("memory += { ptr, size };", "memory += { ptr, size }; memory += { ptr, size };")
                      + releaser + entry("mut void* ptr = malloc(1); free(ptr); return 0;"), "fresh non-null"),
    "external_space": (spaces + "extern abstract #memory memory;\n" + allocator + releaser + valid, None),
    "unresolved_space": ("extern abstract #memory memory;\n" + entry("return 0;"), "external abstract memory space has no definition"),
    "duplicate_space": (spaces + "abstract #memory memory;\n" + entry("return 0;"), "duplicate abstract memory space"),
    "runtime_global_collision": (spaces + "i32 memory = 0;\n" + entry("return 0;"), "runtime global conflicts"),
    "runtime_read": (spaces + entry("discard memory; return 0;"), "not addressable runtime storage"),
    "runtime_global_shadow": (spaces + "namespace local { i32 memory = 1; fn touch() -> i32 { memory += 2; return memory; } }\n" + entry("return local::touch();"), None),
    "local_shadow": (spaces + entry("i32 memory = 1; memory += 2; return memory;"), None),
    "runtime_effect": (spaces + entry("memory -= nullptr; return 0;"), "not addressable runtime storage"),
    "read_before_construction": (bindings + entry(acquire + "i32 result = (i32)*ptr; free(ptr); return result;"), "initialized bytes"),
    "stale_alias": (bindings + entry(acquire + initialize + "mut u08* alias = ptr; " + release + "return (i32)*alias;"), "invalidated lifetime"),
    "leaked": (bindings + entry(acquire + "return 0;"), "owned resource unreleased"),
    "unrelated_address": (spaces + allocator.replace("memory += { ptr, size };", "memory += { (mut void*)nullptr, size };")
                          + entry("discard malloc(1); return 0;"), "fresh observed native address"),
    "generic_native_names": (spaces + allocator.replace("malloc", "acquire_storage") + releaser.replace("free", "release_storage")
                             + valid.replace("malloc", "acquire_storage").replace("free", "release_storage"), None),
    "independent_spaces": (bindings + allocator.replace("malloc", "other_alloc").replace("memory +=", "other +=")
                           + releaser.replace("free", "other_free").replace("memory -=", "other -=")
                           + entry(acquire + initialize + "mut void* separate = other_alloc(1); other_free(separate); "
                                   + "i32 result = (i32)*ptr; " + release + "return result;"), None),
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
    if sys.platform.startswith("linux"):
        (root / "main.cb").write_text(bindings + valid, encoding="utf-8")
        built = subprocess.run([compiler, "--batch", "build", "cinnabar.yaml", "app"], cwd=root,
                               capture_output=True, text=True, timeout=30)
        assert built.returncode == 0, built
        ran = subprocess.run([root / ".build/checked/app"], cwd=root, capture_output=True, timeout=10)
        assert ran.returncode == 42, ran
print("PASS generic abstract memory allocation, release, lifetime and isolation")
