"""Source-only zero-guarded byte replay preserves exact caller checks.

This fixture is intended for a later authorized run on the rebuilt compiler.
It checks small static-library sources, never builds or runs a native app.
The call profiler also verifies that the local byte replay route was exercised.
"""
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile

exe = pathlib.Path(sys.argv[1]).resolve(strict=True)
repo = pathlib.Path(__file__).resolve().parents[4]
prefix = """import <clib>;
export fn guarded_copy(mut void* destination, void* source, usize size) {
    if (size == 0) { return; }
    clib::memcpy(destination, source, size);
}
"""
cases = [
    ("zero_skips_native", """export fn probe() {
        guarded_copy(nullptr, nullptr, 0);
    }
    """, None),
    ("nonzero_exact_bytes", """export fn probe() {
        u08[2] source;
        source[0] = 7; source[1] = 9;
        u08[2] destination;
        guarded_copy((mut void*)&destination[0], (void*)&source[0], 2);
        if (destination[0] != 7 || destination[1] != 9) {
            mut u32* bad = nullptr; *bad = 1;
        }
    }
    """, None),
    ("nonzero_null_rejected", """export fn probe() {
        u08[1] source;
        source[0] = 7;
        guarded_copy(nullptr, (void*)&source[0], 1);
    }
    """, ("null", "storage", "live", "provenance")),
    ("unknown_count_cannot_assume_zero", """export fn probe(usize count) {
        if (count > 1) { return; }
        guarded_copy(nullptr, nullptr, count);
    }
    """, ("null", "storage", "live", "provenance")),
    ("overlap_rejected", """export fn probe() {
        u08[2] source;
        source[0] = 7; source[1] = 9;
        guarded_copy((mut void*)&source[0], (void*)&source[0], 1);
    }
    """, ("overlap", "disjoint")),
]
for label, body, rejected in cases:
    with tempfile.TemporaryDirectory(prefix="local-byte-plan-") as directory:
        root = pathlib.Path(directory)
        # A static producer must expose a real named Cinnabar interface.
        # An exported declaration in a bare entry file can prove correctly
        # yet has no module in which to publish its byte contract.
        (root / "probe.cb").write_text(
            'include <clib>; module probe { include "api.cb"; import "api.cb"; }',
            encoding="utf-8")
        (root / "api.cb").write_text(prefix + body, encoding="utf-8")
        manifest = root / "cinnabar.yaml"
        manifest.write_text(
            'version: "2026.12"\ncompiler: ' + json.dumps(exe.as_posix()) + '\n'
            'default_target: probe\n'
            'platforms:\n  host:\n    triple: host\n    inherit-target-types: true\n'
            '  windows:\n    triple: x86_64-pc-windows-msvc\n    types:\n      - std::platform::Windows\n'
            'profiles:\n  debug:\n    optimization: O0\n    proofs: true\n'
            'targets:\n  probe:\n    type: static\n    entry: probe.cb\n'
            '  clib:\n    type: interface\n    entry: '
            + json.dumps((repo / "libs/clib/main.cb").as_posix()) + '\n',
            encoding="utf-8",
        )
        env = os.environ.copy()
        env["CRUCIBLE_PROOF_PROFILE"] = "calls"
        env["NO_COLOR"] = "1"
        result = subprocess.run(
            [str(exe), "--batch", "check", str(manifest), "probe"],
            cwd=root, env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        if rejected:
            assert result.returncode == 1 and "CAT1010" in output and any(
                word in output.lower() for word in rejected), (label, result.returncode, output)
        else:
            assert result.returncode == 0, (label, result.returncode, output)
        assert re.search(r"PROOF_PROFILE callee [^\r\n]*name=[^\r\n]*guarded_copy[^\r\n]*byte_plan_calls=[1-9]\d*", output), (
            label, "local checked byte replay did not actually run", output)
        print(label, "PASS", flush=True)
