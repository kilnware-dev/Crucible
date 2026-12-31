"""Focused, check-only witnesses for the Win32 nonalertable-sleep proof claim.

Run on the already-built Windows bootstrap:
    python bootstrap/src/tests/libraries/windows_sleep_claim.py path/to/crucible.exe

No generated executable is launched. The only native provider dependency is windows.
"""
import json
import pathlib
import subprocess
import sys
import tempfile

exe = pathlib.Path(sys.argv[1]).resolve(strict=True)
repo = pathlib.Path(__file__).resolve().parents[4]

with_windows = "include <windows>; import <windows>;\n"
loop = """
export fn probe(i128 milliseconds) {
    if (milliseconds <= 0) { return; }
    i128 maximum = (i128)0xfffffffe;
    while (milliseconds > maximum) {
        SLEEP((u32)maximum);
        milliseconds = milliseconds - maximum;
    }
    SLEEP((u32)milliseconds);
}
"""
marker = 'extern "intrinsic" fn abstract_observe_nonalertable_sleep();\n'
cases = [
    (
        "actual_provider_long_sleep",
        with_windows + loop.replace("SLEEP", "win32::Sleep"),
        True,
        None,
    ),
    (
        "unclaimed_native_scalar_loop",
        'extern "system" abstract fn Sleep(u32 duration) { Sleep(duration); }\n'
        + loop.replace("SLEEP", "Sleep"),
        False,
        "loop did not converge",
    ),
    (
        "marker_before_observation",
        marker + 'extern "system" abstract fn Sleep(u32 duration) { '
        'abstract_observe_nonalertable_sleep(); Sleep(duration); }\n'
        'export fn probe() { Sleep(1); }\n',
        False,
        "nonalertable sleep claim requires the actual observed native void operation",
    ),
    (
        "ordinary_direct_marker",
        marker + "export fn probe() { abstract_observe_nonalertable_sleep(); }\n",
        False,
        "abstract proof intrinsic is only valid in an abstract contract",
    ),
    (
        "actual_sleep_grants_no_backing",
        with_windows + "export fn probe() { win32::Sleep(1); "
        "mut u32* pointer = nullptr; *pointer = 1; }\n",
        True,
        "CAT1010",
    ),
]

def check_case(label, source, needs_windows, rejection):
    with tempfile.TemporaryDirectory(prefix="crucible-sleep-claim-") as directory:
        root = pathlib.Path(directory)
        (root / "probe.cb").write_text(source, encoding="utf-8")
        manifest = root / "cinnabar.yaml"
        text = (
            'version: "2026.12"\n'
            'compiler: ' + json.dumps(exe.as_posix()) + '\n'
            'default_target: probe\n'
            'platforms:\n'
            '  host:\n    triple: host\n    inherit-target-types: true\n'
            '  windows:\n    triple: x86_64-pc-windows-msvc\n'
            '    types:\n      - std::platform::Windows\n'
            'profiles:\n  debug:\n    optimization: O0\n    proofs: true\n'
            'targets:\n'
            '  probe:\n    type: static\n    entry: probe.cb\n'
        )
        if needs_windows:
            text += (
                '  windows:\n    type: static\n    entry: '
                + json.dumps((repo / "libs/windows/main.cb").as_posix()) + '\n'
            )
        manifest.write_text(text, encoding="utf-8")
        result = subprocess.run(
            [str(exe), "--batch", "check", str(manifest), "probe"],
            cwd=root, stdin=subprocess.DEVNULL, capture_output=True, timeout=60,
        )
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        if rejection is None:
            ok = result.returncode == 0
        else:
            ok = result.returncode == 1 and rejection in output
            if label == "actual_sleep_grants_no_backing":
                ok = ok and any(word in output.lower() for word in ("null", "storage", "provenance"))
        assert ok, f"{label}: exit {result.returncode}\n{output}"
        print(f"PASS {label}: {'accepted' if rejection is None else 'rejected as required'}", flush=True)

for case in cases:
    check_case(*case)
