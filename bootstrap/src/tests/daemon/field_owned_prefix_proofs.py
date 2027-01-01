"""Focused checks of actual field-owned counted scalar fill induction.

Only C library contracts and a small source class are checked in the actual
executable caller context, rather than an arbitrary library receiver root. No application
is built or executed. The known last element must survive proof summarization.
"""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve(strict=True)
repo = Path(__file__).resolve().parents[4]
baseline = "--baseline" in sys.argv[2:]
constructor_baseline = "--constructor-baseline" in sys.argv[2:]

source = """include <clib>; import <clib>;
class owned_buffer {
  public:
    fn owned_buffer() {}
    fn data(mut this) -> mut char* { return this.storage; }
    fn fill(mut this, usize count) {
        for (usize index = 0; index < count; ++index) {
            @this.data()[index] = 'B';
        }
    }
    mut char* storage;
    u32 preserved;
}
fn main(i32 argc, char** argv) -> i32 {
    owned_buffer buffer;
    buffer.preserved = 7;
    mut char* scratch = (mut char*)clib::malloc(128);
    if (scratch == nullptr) { return 0; }
    for (usize index = 0; index < 128; ++index) { new char(void) @ (scratch + index); }
    clib::memset(scratch, 65, 128);
    buffer.storage = scratch;
    @buffer.fill(128);
    if (buffer.preserved != 7 || scratch[0] != 'B' || scratch[127] != 'B') {
        i32* bad = nullptr; discard *bad;
    }
    for (usize index = 0; index < 128; ++index) { discard $scratch[index]; }
    clib::free(scratch);
    buffer.storage = nullptr;
    return 0;
}
"""
constructor = """include <clib>; import <clib>;
class owned_buffer {
  public:
    fn owned_buffer() {
        mut usize* scratch = (mut usize*)clib::malloc(128 * #sizeof(usize));
        if (scratch == nullptr) { clib::abort(); }
        for (usize index = 0; index < 128; ++index) { new usize(void) @ (scratch + index); }
        clib::memset(scratch, 0, 128 * #sizeof(usize));
        this.storage = scratch;
        this.preserved = 7;
        @this.fill(128);
        if (this.preserved != 7 || this.storage[0] != 3 || this.storage[127] != 3) {
            i32* bad = nullptr; discard *bad;
        }
    }
    fn ~owned_buffer() {
        for (usize index = 0; index < 128; ++index) { discard $this.storage[index]; }
        clib::free(this.storage);
    }
    fn data(mut this) -> mut usize* { return this.storage; }
    fn fill(mut this, usize count) {
        for (usize index = 0; index < count; ++index) {
            @this.data()[index] = 3;
        }
    }
    mut usize* storage;
    u32 preserved;
}
"""
# Designated nested member accesses can emit an unused checked aggregate
# load during lowering. The actual field-owned store/filled values should
# still prove, including when a second record field remains unchanged.
nested = source.replace("fn main(i32 argc, char** argv) -> i32 {", """class outer_buffer {
  public:
    fn outer_buffer() {}
    fn fill(mut this, usize count) {
        for (usize index = 0; index < count; ++index) {
            @this.inner.data()[index] = 'B';
        }
    }
    owned_buffer inner;
}
fn main(i32 argc, char** argv) -> i32 {""").replace(
    "owned_buffer buffer;", "outer_buffer buffer;").replace(
    "buffer.preserved", "buffer.inner.preserved").replace(
    "buffer.storage", "buffer.inner.storage")
nested_baseline = "--nested-baseline" in sys.argv[2:]

cases = [
    ("field_owned_constant_fill", source, None),
    ("nested_field_owned_constant_fill", nested, None),
    ("nested_field_future_oob",
     nested.replace("index < count; ++index", "index <= count; ++index"), "CAT1010"),
    ("nested_field_wrong_constant",
     nested.replace("scratch[127] != 'B'", "scratch[127] != 'A'"), "CAT1010"),
    ("field_owned_future_oob",
     source.replace("index < count; ++index", "index <= count; ++index"), "CAT1010"),
    ("field_owned_wrong_constant_is_not_preserved",
     source.replace("scratch[127] != 'B'", "scratch[127] != 'A'"), "CAT1010"),
    ("constructor_local_owner_transit", constructor +
     "fn main(i32 argc, char** argv) -> i32 { owned_buffer buffer; return 0; }\n", None),
    ("constructor_global_owner_transit", constructor +
     "const owned_buffer buffer;\nfn main(i32 argc, char** argv) -> i32 { return 0; }\n", None),
    ("field_owned_ownership_debt_survives",
     source.replace("    for (usize index = 0; index < 128; ++index) { discard $scratch[index]; }\n    clib::free(scratch);\n    buffer.storage = nullptr;\n",""), "CAT1010"),
]
for label, text, diagnostic in cases:
    if nested_baseline and label != "nested_field_owned_constant_fill":
        continue
    if baseline and label != "field_owned_constant_fill":
        continue
    if constructor_baseline and not label.startswith("constructor_"):
        continue
    with tempfile.TemporaryDirectory(prefix="field-owned-prefix-") as directory:
        root = Path(directory)
        (root / "probe.cb").write_text(text, encoding="utf-8")
        manifest = root / "cinnabar.yaml"
        manifest.write_text(f"""version: "2026.12"
compiler: {json.dumps(exe.as_posix())}
default_target: probe
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:
  debug:
    optimization: O0
    proofs: true
targets:
  probe:
    type: executable
    entry: probe.cb
  clib:
    type: interface
    entry: {json.dumps((repo / "libs/clib/main.cb").as_posix())}
""", encoding="utf-8")
        result = subprocess.run([str(exe), "--batch", "check", str(manifest), "probe"],
                                cwd=root, stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        if baseline or constructor_baseline or nested_baseline:
            assert result.returncode == 1 and "CAT1010" in output and "loop did not converge" in output, (
                label, result.returncode, output)
            print(label, "reproduced missing field-owned induction", flush=True)
        elif diagnostic is None:
            assert result.returncode == 0, (label, result.returncode, output)
            print(label, "PASS accepted", flush=True)
        else:
            assert result.returncode == 1 and diagnostic in output, (label, result.returncode, output)
            print(label, "PASS rejected", flush=True)
