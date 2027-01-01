"""Focused proof recursion, native stack safety, and opt-in profile parity.

Run on the already-built Windows compiler; this only checks three small source
fixtures. It never builds or executes an application. The deep case must fail
with a proof diagnostic, not terminate with the Windows stack-overflow status.
"""
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile

exe = pathlib.Path(sys.argv[1]).resolve(strict=True)
source = """fn fill(mut u08* pointer, usize count) {
    if (count == 0) { return; }
    pointer[count - 1] = 7;
    fill(pointer,count - 1);
}
fn main(i32 argc, char** argv) -> i32 {
    u08[8] bytes;
    fill((mut u08*)&bytes[0],8);
    return (i32)bytes[7] - 7;
}
"""
deep = source.replace("u08[8]", "u08[96]").replace("&bytes[0],8", "&bytes[0],96")
bad = source.replace("&bytes[0],8", "&bytes[0],9")
profile_end = re.compile(
    r"PROOF_PROFILE end session=(\d+) root=(\d+) status=(\w+) "
    r"elapsed_us=(\d+) steps=(\d+) paths=(\d+) budget_calls=(\d+) "
    r"max_depth=(\d+) max_growth=(\d+) min_remaining=(\d+)"
)
diagnostic = re.compile(r"error CAT1010:([^\r\n]*)")

def check(label, text, expected, mode=None):
    with tempfile.TemporaryDirectory(prefix="proof-native-stack-") as directory:
        root = pathlib.Path(directory)
        (root / "main.cb").write_text(text, encoding="utf-8")
        manifest = root / "cinnabar.yaml"
        manifest.write_text(
            'version: "2026.12"\n'
            'compiler: ' + json.dumps(exe.as_posix()) + '\n'
            'default_target: app\n'
            'platforms:\n  host:\n    triple: host\n    inherit-target-types: true\n'
            '  windows:\n    triple: x86_64-pc-windows-msvc\n    types:\n      - std::platform::Windows\n'
            'profiles:\n  debug:\n    optimization: O0\n    proofs: true\n'
            'targets:\n  app:\n    type: executable\n    entry: main.cb\n', encoding="utf-8")
        env = os.environ.copy()
        env.pop("CRUCIBLE_PROOF_PROFILE", None)
        env["NO_COLOR"] = "1"
        if mode:
            env["CRUCIBLE_PROOF_PROFILE"] = mode
        result = subprocess.run(
            [str(exe), "--batch", "check", str(manifest), "app"],
            cwd=root, env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=90)
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        assert result.returncode == expected, (label, result.returncode, output)
        if expected:
            assert "CAT1010" in output, (label, output)
        else:
            assert "Check succeeded" in output, (label, output)
        records = profile_end.findall(output)
        if mode:
            assert records, (label, "missing profile completion", output)
            assert all(int(x[6]) >= int(x[4]) for x in records), (label, records)
            assert any(int(x[7]) >= 2 for x in records), (label, records)
            if sys.platform == "win32":
                assert any(int(x[9]) > 0 for x in records), (label, records)
        else:
            assert "PROOF_PROFILE " not in output, (label, output)
        print(f"{label} PASS", flush=True)
        return sorted(diagnostic.findall(output)), output

if "--guard-only" in sys.argv[2:]:
    # The same linked object code with a deliberately reduced native reserve
    # should reject before the Win64 interpreter exhausts its real stack.
    _, output = check("deep_native_headroom_reject", deep, 1, "stack")
    assert "native verifier stack headroom exhausted" in output, output
else:
    assert check("valid_normal", source, 0)[0] == check("valid_profile", source, 0, "1")[0]
    assert check("invalid_normal", bad, 1)[0] == check("invalid_profile", bad, 1, "1")[0]
    _, deep_output = check("deep_reject_without_crash", deep, 1, "stack")
    assert ("budget exhausted" in deep_output or "native verifier stack headroom exhausted" in deep_output), deep_output
