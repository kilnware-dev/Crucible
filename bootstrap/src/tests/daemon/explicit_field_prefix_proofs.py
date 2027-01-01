"""Check-only independent scalar placement representation and alias generations.

Setup deliberately creates exact independent objects rather than a counted
typed prefix. The actual field-owned fill being proved remains one loop.
No application is built/executed; only C library contracts are used.
"""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve(strict=True)
repo = Path(__file__).resolve().parents[4]
baseline = "--baseline" in sys.argv[2:]
placements = "\n".join(f"    new usize() @ (scratch + {index});" for index in range(128))
source = """include <clib>; import <clib>;
class owned_buffer {
  public:
    fn owned_buffer() {}
    fn data(mut this) -> mut usize* { return this.storage; }
    fn fill(mut this, usize count) {
        for (usize index = 0; index < count; ++index) {
            @this.data()[index] = 3;
        }
    }
    mut usize* storage;
    u32 preserved;
}
fn main(i32 argc, char** argv) -> i32 {
    owned_buffer buffer;
    buffer.preserved = 7;
    mut usize* scratch = (mut usize*)clib::malloc(128 * #sizeof(usize));
    if (scratch == nullptr) { return 0; }
PLACEMENTS
    buffer.storage = scratch;
    mut usize* alias = &scratch[127];
    @buffer.fill(128);
    if (buffer.preserved != 7 || scratch[0] != 3 || *alias != 3) {
        i32* bad = nullptr; discard *bad;
    }
AFTER
    for (usize index = 0; index < 128; ++index) { discard $scratch[index]; }
    clib::free(scratch);
    buffer.storage = nullptr;
    return 0;
}
""".replace("PLACEMENTS",placements)
cases = [
    ("explicit_generation_preserved", source.replace("AFTER", ""), None),
    ("explicit_generation_reconstructed_rejects_old_alias",
     source.replace("AFTER", """    discard $scratch[127];
    new usize() @ (scratch + 127);
    discard *alias;"""), "invalidated lifetime of a scalar placement object"),
]
for label, text, diagnostic in cases:
    if baseline and diagnostic:
        continue
    with tempfile.TemporaryDirectory(prefix="explicit-field-prefix-") as directory:
        root = Path(directory)
        (root / "main.cb").write_text(text, encoding="utf-8")
        manifest = root / "cinnabar.yaml"
        manifest.write_text(f"""version: "2026.12"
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
""", encoding="utf-8")
        result = subprocess.run([str(exe), "--batch", "check", str(manifest), "app"],
                                cwd=root, stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        if baseline:
            assert result.returncode == 1 and "CAT1010" in output and "loop did not converge" in output, (
                label, result.returncode, output)
            print(label, "reproduced missing explicit scalar prefix representation", flush=True)
        elif diagnostic is None:
            assert result.returncode == 0, (label, result.returncode, output)
            print(label, "PASS accepted", flush=True)
        else:
            assert result.returncode == 1 and "CAT1010" in output and diagnostic in output, (
                label, result.returncode, output)
            print(label, "PASS rejected stale independent generation", flush=True)
