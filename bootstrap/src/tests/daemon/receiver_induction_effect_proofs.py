"""Reject invalid mutations outside the checked receiver-step invariant.

The exact user positive and stale-generation negative remain in
runtime_vector_induction_proofs.py. These additions exercise extra indexed
writes, failed appends, a destructive helper and hidden global writes.
All checks use the real construction-proof vector; no executable runs.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve(strict=True)
example = Path(__file__).resolve().parents[4] / "examples/construction-proof/vector"
source = (example / "main.cb").read_text(encoding="utf-8")
provider = source[:source.index("fn main")]
manifest = (example / "cinnabar.yaml").read_text(encoding="utf-8")
entry = """
fn main(i32 argc, char** argv) -> i32 {
    usize n = (usize)argc;
    if (n < 2 || n > 100) { return 0; }
    byte_vector bytes;
    if (!@bytes.reserve(n)) { return 0; }
    for (usize i = 0; i < n; ++i) { discard @bytes.push_back(1); }
    AFTER
    return 0;
}
"""
extra = provider.replace("this.data[this.length] = value;", """this.data[this.length] = value;
      this.data[this.length + 1] = value;""")
failed = provider.replace("fn push_back(mut this, u08 value) -> bool {",
                          "fn push_back(mut this, u08 value) -> bool {\n      if (this.length != 0) { return false; }")
released = provider.replace("this.length = this.length + 1;\n      return true;",
                            "this.length = this.length + 1;\n      @this.release();\n      return true;")
global_effect = "mut usize observed = 0;\n" + provider.replace(
    "this.data[this.length] = value;",
    "this.data[this.length] = value;\n      observed = observed + 1;")
cases = [
    ("extra_indexed_write_may_overrun", extra, "discard bytes[n - 1];"),
    ("failed_push_cannot_establish_initialized_prefix", failed, "discard bytes[n - 1];"),
    ("destructive_push_cannot_preserve_backing", released, "discard bytes[0];"),
    ("global_mutation_cannot_be_ignored", global_effect,
        "if (observed == n) { i32* bad = nullptr; discard *bad; }"),
]
with tempfile.TemporaryDirectory(prefix="receiver-induction-effects-") as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for label, implementation, after in cases:
        (root / "main.cb").write_text(implementation + entry.replace("AFTER", after), encoding="utf-8")
        result = subprocess.run([str(exe), "--batch", "check", "cinnabar.yaml", "app"],
                                cwd=root, stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        assert result.returncode == 1 and "CAT1010" in output, (label, result.returncode, output)
        print(label, "PASS rejected", flush=True)
