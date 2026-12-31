"""Actual reserved-byte copy induction and initialized-prefix boundary.

Uses the real example provider and semantic-only checks (no linking/execution).
The successful reserve copies only the old initialized logical length, not
the entire newly live capacity.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve(strict=True)
example = Path(__file__).resolve().parents[4] / "examples/construction-proof/vector"
source = (example / "main.cb").read_text(encoding="utf-8")
provider = source[:source.index("fn main")]
manifest = (example / "cinnabar.yaml").read_text(encoding="utf-8")
main = """
fn main(i32 argc, char** argv) -> i32 {
    usize n = (usize)argc;
    if (n < 2 || n > 100) { return 0; }
    byte_vector bytes;
    if (!@bytes.reserve(n)) { return 0; }
    for (usize i = 0; i < n; ++i) { discard @bytes.push_back(1); }
    if (!@bytes.reserve(n * 2)) { return 0; }
    discard bytes[n - 1];
    return 0;
}
"""
cases = [
    ("actual_counted_copy_prefix", main, None),
    ("copy_does_not_initialize_new_suffix", main.replace(
        "discard bytes[n - 1];", "discard bytes[n];"), "initializ"),
]
with tempfile.TemporaryDirectory(prefix="raw-byte-copy-") as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for label, body, expected in cases:
        (root / "main.cb").write_text(provider + body, encoding="utf-8")
        run = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "app"],
                             cwd=root, stdin=subprocess.DEVNULL,
                             capture_output=True, timeout=60)
        output = (run.stdout + run.stderr).decode("utf-8", errors="replace")
        print(label, "exit", run.returncode, flush=True)
        if expected is None:
            assert run.returncode == 0, (label, output)
        else:
            assert run.returncode != 0 and "CAT1010" in output and expected in output.lower(), (label, output)
            assert "loop did not converge" not in output, (label, output)
