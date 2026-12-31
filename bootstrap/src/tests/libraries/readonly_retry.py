"""Focused semantic checks for the exact read-only Win32 address retry invariant.

Run against the already-built PC compiler. No probe executable is generated
or launched. Only the windows/clib providers may be materialized by check.
"""
import json
import pathlib
import subprocess
import sys
import tempfile

exe = pathlib.Path(sys.argv[1]).resolve(strict=True)
repo = pathlib.Path(__file__).resolve().parents[4]
prefix = """include <windows>;
import <windows>;
include <clib>;
import <clib>;
extern "intrinsic" {
    template<typename value_t>
    fn atomic_load(value_t& value, u08 ordering) -> value_t;
}
template<typename value_t>
fn wait_one(value_t& value, value_t expected) {
    if (win32::WaitOnAddress(&value, &expected, #sizeof(value_t), win32::INFINITE) == win32::BOOL::FALSE) {
        clib::abort();
    }
}
template<typename value_t>
fn retry(value_t& value, value_t expected) {
    while (atomic_load<value_t>(value, (u08)0) == expected) {
        wait_one<value_t>(value, expected);
    }
}
"""
cases = [
    (
        "valid_readonly_atomic_wait",
        prefix + "export fn probe(u32 start, u32 expected) { mut u32 value = start; retry<u32>(value, expected); }\n",
        False,
    ),
    (
        "missing_backing",
        prefix + "export fn probe() { mut u32* value = nullptr; retry<u32>(*value, 0); }\n",
        True,
    ),
    (
        "misaligned_designation",
        prefix + """export fn probe() {
            mut u32[2] words;
            mut u08* bytes = (mut u08*)&words[0];
            mut u32* bad = (mut u32*)(bytes + 1);
            retry<u32>(*bad, 0);
        }\n""",
        True,
    ),
    (
        "unsafe_wait_body",
        prefix + """export fn probe(u32 start, u32 expected) {
            mut u32 value = start;
            while (atomic_load<u32>(value, (u08)0) == expected) {
                wait_one<u32>(value, expected);
                mut u32* bad = nullptr;
                *bad = 1;
            }
        }\n""",
        True,
    ),
]

def check(label, source, rejected):
    with tempfile.TemporaryDirectory(prefix="crucible-readonly-retry-") as directory:
        root = pathlib.Path(directory)
        (root / "probe.cb").write_text(source, encoding="utf-8")
        manifest = root / "cinnabar.yaml"
        manifest.write_text(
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
            '  windows:\n    type: static\n    entry: '
            + json.dumps((repo / "libs/windows/main.cb").as_posix()) + '\n'
            '  clib:\n    type: interface\n    entry: '
            + json.dumps((repo / "libs/clib/main.cb").as_posix()) + '\n',
            encoding="utf-8",
        )
        result = subprocess.run(
            [str(exe), "--batch", "check", str(manifest), "probe"],
            cwd=root, stdin=subprocess.DEVNULL, capture_output=True, timeout=60,
        )
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        if rejected:
            ok = result.returncode == 1 and "CAT1010" in output and any(
                word in output.lower() for word in ("null", "live region", "aligned", "alignment", "storage", "lifetime", "bounds", "proven available", "exact live integral object")
            )
        else:
            ok = result.returncode == 0
        assert ok, f"{label}: exit {result.returncode}\n{output}"
        print(f"PASS {label}: {'rejected as required' if rejected else 'accepted'}", flush=True)

for case in cases:
    if len(sys.argv) == 2 or case[0] in sys.argv[2:]:
        check(*case)
