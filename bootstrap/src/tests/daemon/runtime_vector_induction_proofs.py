"""Exact bounded runtime-vector reference safety and growth counterexample.

These semantic-only checks use the real construction-proof byte_vector;
no native target is linked or executed.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
example = Path(__file__).resolve().parents[4] / "examples/construction-proof/vector"
source = (example / "main.cb").read_text(encoding="utf-8")
manifest = (example / "cinnabar.yaml").read_text(encoding="utf-8")
provider = source[:source.index("fn main")]
main = """
fn main(i32 argc, char** argv) -> i32 {
    usize n = (usize)argc;
    if (n < 2 || n > 100) { return 0; }
    byte_vector bytes;
    if (!@bytes.reserve(n)) { return 0; }
    for (usize i = 0; i < n; ++i) { discard @bytes.push_back(1); }
    mut u08& a = bytes[0];
    discard @bytes.push_back(2);
    if (@bytes.push_back(3)) { return 0; }
    a = 1;
    return 0;
}
"""

# On success, reserve(n) provides n slots and the first n appends cannot
# allocate. The first extra push either fails unchanged or succeeds by
# doubling capacity. In the latter case the second extra push cannot fail
# (n >= 2), hence the write is reachable only if neither extra push grows.
# Reversing the second success guard instead permits a stale reference.
cases = [
    ("bounded_runtime_vector_preserved", main, None),
    ("bounded_runtime_vector_stale_after_growth", main.replace(
        "if (@bytes.push_back(3)) { return 0; }",
        "if (!@bytes.push_back(3)) { return 0; }"), "invalidated lifetime"),
]
with tempfile.TemporaryDirectory(prefix="crucible-runtime-vector-induction-") as temporary:
    project = Path(temporary)
    (project / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for name, body, diagnostic in cases:
        (project / "main.cb").write_text(provider + body, encoding="utf-8")
        run = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "app"],
                             cwd=project, capture_output=True, text=True, timeout=60)
        output = run.stdout + run.stderr
        print(name, "exit", run.returncode, flush=True)
        assert (run.returncode == 0 if diagnostic is None else
                run.returncode != 0 and "CAT1010" in output and diagnostic in output), (name, output)
