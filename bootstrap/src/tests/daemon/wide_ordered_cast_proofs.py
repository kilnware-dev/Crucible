"""Check-only witnesses for ordered wide-to-narrow cast precision.

The positive case checks a predecessor of a guarded u128 sum; the negative
cases make an invalid dereference reachable if a potentially lossy cast is
correctly kept distinct. No generated program is built or executed.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve(strict=True)
manifest = """version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: static
    entry: main.cb
"""
cases = [
    (
        "ordered_predecessor_cast",
        r'''export fn probe(usize first, usize second) {
    u128 partial = (u128)first + 2;
    u128 total = partial + (u128)second + 3;
    u128 limit = ((u128)1 << 64) - 1;
    if (total > limit) { return; }
    usize narrowed = (usize)partial;
    if ((u128)narrowed != partial) {
        i32* bad = nullptr;
        discard *bad;
    }
}
''',
        True,
    ),
    (
        "ordered_predecessor_offset",
        r'''export fn probe(usize first, usize second) {
    u128 partial = (u128)first + 2;
    u128 total = partial + (u128)second + 1;
    if (total > (u128)32) { return; }
    usize narrowed = (usize)partial;
    u08[32] storage;
    storage[narrowed] = (u08)1;
}
''',
        True,
    ),
    (
        "unchecked_wide_cast",
        r'''export fn probe(usize first) {
    u128 partial = (u128)first + 2;
    usize narrowed = (usize)partial;
    if ((u128)narrowed == partial) { return; }
    i32* bad = nullptr;
    discard *bad;
}
''',
        False,
    ),
    (
        "negative_signed_cast",
        r'''export fn probe(i128 input) {
    if (input >= 0) { return; }
    usize narrowed = (usize)input;
    if ((i128)narrowed == input) { return; }
    i32* bad = nullptr;
    discard *bad;
}
''',
        False,
    ),
]

for name, source, accepted in cases:
    with tempfile.TemporaryDirectory(prefix="ordered-cast-proof-") as directory:
        root = Path(directory)
        (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
        (root / "probe.cb").write_text(source, encoding="utf-8")
        (root / "main.cb").write_text('module app { include "probe.cb"; import "probe.cb"; }', encoding="utf-8")
        checked = subprocess.run(
            [compiler, "--batch", "check", "cinnabar.yaml", "app"],
            cwd=root, capture_output=True, timeout=60,
        )
        output = (checked.stdout + checked.stderr).decode("utf-8", errors="replace")
        if accepted:
            assert checked.returncode == 0, (name, output)
        else:
            assert checked.returncode != 0 and "CAT1010" in output and (
                "null" in output.lower() or "live region" in output.lower()
            ), (name, output)
        print(name, "PASS", flush=True)
