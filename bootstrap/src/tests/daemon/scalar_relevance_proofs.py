"""Check-only witnesses for closed scalar argument relevance.

No native program or standard-library target is built or executed. Run with
--baseline on the immutable prior compiler; run --projected after integration
to require the checked equivalence class actually reuses one exact summary.
"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve(strict=True)
projected = "--projected" in sys.argv[2:]
env = os.environ.copy()
env["CRUCIBLE_PROOF_PROFILE"] = "calls"
env["NO_COLOR"] = "1"

bad = "mut i32* invalid = nullptr; return *invalid;"
positive = """fn leaf(u32 value, i32 noise) -> u32 {
    i32 copied = noise;
    discard copied;
    return value * 7;
}
fn main(i32 argc, char** argv) -> i32 {
    if (leaf(1, argc) != 7) { BAD }
    if (leaf(1, 123) != 7) { BAD }
    if (leaf(1, 456) != 7) { BAD }
    return 0;
}
""".replace("BAD", bad)

discarded = """fn checked(i32 value, i32 divisor) -> i32 {
    discard 12 / divisor;
    return value * 7;
}
fn main(i32 argc, char** argv) -> i32 {
    if (checked(1, 3) != 7) { return 1; }
    return checked(1, 0);
}
"""
branch = """fn choose(u32 value, bool selector) -> u32 {
    if (selector) { return value; }
    return value + 1;
}
fn main(i32 argc, char** argv) -> i32 {
    if (choose(7, true) != 7) { return 1; }
    if (choose(7, false) == 8) { BAD }
    return 0;
}
""".replace("BAD", bad)
returned = """fn choose(u32 value, i32 noise) -> u32 { return value + 1; }
fn main(i32 argc, char** argv) -> i32 {
    if (choose(6, argc) != 7) { return 1; }
    if (choose(7, argc) == 8) { BAD }
    return 0;
}
""".replace("BAD", bad)
caller = """fn leaf(u32 value, i32 noise) -> u32 { return value * 7; }
fn main(i32 argc, char** argv) -> i32 {
    if (leaf(1, 3) != 7) { return 1; }
    return (i32)leaf(1, 12 / argc);
}
"""
# A local slot's stored value must remain relevant when a later load is
# returned, even if the return has no direct parameter SSA operand.
slot = """fn choose(i32 value, i32 noise) -> i32 {
    i32 copied = noise;
    return copied;
}
fn main(i32 argc, char** argv) -> i32 {
    if (choose(1, 3) != 3) { return 1; }
    if (choose(1, 4) == 4) { BAD }
    return 0;
}
""".replace("BAD", bad)
cases = [
    ("irrelevant_symbolic_and_exact_input", positive, None),
    ("discarded_divisor_is_obligation", discarded, "nonzero divisor"),
    ("branch_decision_remains_relevant", branch, "null"),
    ("returned_value_remains_relevant", returned, "null"),
    ("caller_argument_evaluation_remains_checked", caller, "nonzero divisor"),
    ("local_slot_flow_remains_relevant", slot, "null"),
]
profile = re.compile(
    r"name=leaf invoke=([0-9]+) external=[0-9]+ dispatch=([0-9]+) scalar_summary_returns=([0-9]+)")
for label, text, diagnostic in cases:
    with tempfile.TemporaryDirectory(prefix="scalar-relevance-") as directory:
        root = Path(directory)
        (root / "main.cb").write_text(text, encoding="utf-8")
        (root / "cinnabar.yaml").write_text(f"""version: "2026.12"
compiler: {json.dumps(exe.as_posix())}
default_target: app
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
""", encoding="utf-8")
        result = subprocess.run([str(exe), "--batch", "check", str(root / "cinnabar.yaml"), "app"],
                                cwd=root, env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        if diagnostic is None:
            assert result.returncode == 0, (label, output)
            records = [tuple(map(int, matched)) for matched in profile.findall(output)]
            assert records, (label, "missing profile", output)
            # Locate the main root with all three call sites. One symbolic
            # partition probe plus one exact representative are sufficient.
            actual = next((record for record in records if record[1] == 3), None)
            assert actual is not None, (label, records)
            print(label, "invoke/dispatch/summary_returns", actual, flush=True)
            if projected:
                assert actual[0] <= 2 and actual[2] == 3, (label, actual, output)
        else:
            assert result.returncode == 1 and "CAT1010" in output and diagnostic in output.lower(), (
                label, result.returncode, output)
            print(label, "PASS", flush=True)
