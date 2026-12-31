"""Publication-only source-global counted fill versus actual native exposure.

All cases are semantic-only. The exposed cases are conservative completeness
boundaries, not assertions that the source is inherently invalid.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve(strict=True)
repo = Path(__file__).resolve().parents[4]
baseline = "--baseline" in sys.argv[2:]
count = 128
manifest = f"""version: "2026.12"
compiler: {json.dumps(exe.as_posix())}
default_target: app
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
  app:
    type: executable
    entry: main.cb
  clib:
    type: interface
    entry: {json.dumps((repo / "libs/clib/main.cb").as_posix())}
"""
# The bound native-borrow claim enables the actual native exposure domain
# for the entire program, including startup; the observation executes later.
source = """include <clib>; import <clib>;
extern "intrinsic" {
    template<typename value_t> fn abstract_observe_borrowed_value(mut value_t* pointer);
}
extern "C" abstract fn borrow_int(mut i32* source) -> mut i32* {
    mut i32* observed=borrow_int(source);
    abstract_observe_borrowed_value<i32>(observed);
    return observed;
}
extern "C" abstract fn observe_bits(usize bits) { observe_bits(bits); }
class owner {
 public:
  fn owner() {
    @this.allocate();
    @this.fill(128);
    if (this.storage[0] != 3 || this.storage[127] != 3) { i32* bad=nullptr; discard *bad; }
  }
  fn allocate(mut this) {
    mut usize* scratch=(mut usize*)clib::malloc(128 * #sizeof(usize));
    if (scratch==nullptr) { clib::abort(); }
""" + "".join(f"    new usize(1) @ (scratch + {i});\n" for i in range(count)) + """
    this.storage=scratch;
  }
  fn ~owner() {
""" + "".join(f"    discard $this.storage[{i}];\n" for i in range(count)) + """
    clib::free(this.storage);
  }
  fn data(mut this)->mut usize* { return this.storage; }
  fn fill(mut this, usize count) {
    for (usize index=0; index<count; ++index) { @this.data()[index]=3; }
  }
  mut usize* storage;
}
const owner buffer;
fn main(i32 argc,char** argv)->i32 { mut i32 source=7; discard borrow_int(&source); return 0; }
"""
cases = [
    ("source_global_publication_only", source, False),
    ("native_observed_then_republished", source.replace(
        "@this.allocate();", "@this.allocate(); clib::memset(this.storage,0,128 * #sizeof(usize)); this.storage=this.storage;"), True),
    ("integer_smuggling_before_publication", source.replace(
        "this.storage=scratch;", "observe_bits((usize)(scratch + 7)); this.storage=scratch;"), True),
    ("integer_smuggling_after_publication", source.replace(
        "@this.allocate();", "@this.allocate(); observe_bits((usize)this.storage); this.storage=this.storage;"), True),
    ("signed_integer_smuggling_before_publication", source.replace(
        "this.storage=scratch;", "observe_bits((usize)(i64)(scratch + 7)); this.storage=scratch;"), True),
    ("ptrdiff_smuggling_after_publication", source.replace(
        "@this.allocate();", "@this.allocate(); observe_bits((usize)(ptrdiff)this.storage); this.storage=this.storage;"), True),
]
with tempfile.TemporaryDirectory(prefix="global-publication-prefix-") as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for label, text, reject in cases:
        (root / "main.cb").write_text(text, encoding="utf-8")
        run = subprocess.run([exe, "--batch", "check", str(root / "cinnabar.yaml"), "app"], cwd=root,
                             capture_output=True, timeout=60, stdin=subprocess.DEVNULL,
                             env=dict(os.environ, CRUCIBLE_PROOF_PREFIX_TRACE="fill"))
        output = (run.stdout + run.stderr).decode("utf-8", errors="replace")
        print(label, "exit", run.returncode, flush=True)
        if reject or baseline:
            assert run.returncode != 0 and "loop did not converge" in output and "function=owner::fill" in output, (label, output)
        else:
            assert run.returncode == 0, (label, output)
