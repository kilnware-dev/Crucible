"""Focused proof/performance witness for actual Win32 counted output.

Use one or more already-built PC compiler paths. The positive profile runs in
forward then reverse compiler order to reduce timing-order bias; the other
cases prove preservation or reject a stale value. No native program is built
or executed, and the std target is not included.
"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

repo = Path(__file__).resolve().parents[4]
compilers = [Path(arg).resolve(strict=True) for arg in sys.argv[1:] if not arg.startswith("--")]
if not compilers:
    raise SystemExit("usage: win32_fixed_output_profile.py COMPILER [COMPILER ...] [--profile-only]")

source = """include <windows>;
import <windows>;
export fn probe(u32 status) -> i32 {
    wchar[1024] wide;
    u32 length = win32::FormatMessageW(0x1200, nullptr, status, 0, &wide[0], 1024, nullptr);
    if (length != 0 && length <= 1024) {
        i32 count = win32::WideCharToMultiByte(65001, 128, &wide[0], (i32)length, nullptr, 0, nullptr, nullptr);
        if (count > 0 && count <= CAPACITY) {
            char[3072] bytes;
            BEFORE
            i32 converted = win32::WideCharToMultiByte(65001, 128, &wide[0], (i32)length, DESTINATION, count, nullptr, nullptr);
            if (converted == count) { AFTER }
        }
    }
    return 0;
}
"""

def make(capacity, before="", destination="&bytes[0]", after="return (i32)bytes[0];"):
    return source.replace("CAPACITY", str(capacity)).replace("BEFORE", before).replace(
        "DESTINATION", destination).replace("AFTER", after)

unexpected = "mut char* bad = nullptr; return (i32)*bad;"
cases = {
    "profile": (make(3072), None),
    "preserved_prefix": (make(3071, "bytes[0] = 'x';", "&bytes[1]",
        "if (bytes[0] != 'x') { " + unexpected + " } return 0;"), None),
    "preserved_suffix": (make(3071, "bytes[3071] = 'x';",
        after="if (bytes[3071] != 'x') { " + unexpected + " } return 0;"), None),
    "affected_value_forgotten": (make(3072, "bytes[0] = 'x';",
        after="if (bytes[0] != 'x') { " + unexpected + " } return 0;"), "null"),
}
profile = re.compile(r"name=win32::WideCharToMultiByte invoke=(d+).*?self_us=(d+).*?self_budgets=(d+)")
root_profile = re.compile(r"name=probe invoke=(d+).*?inclusive_us=(d+).*?inclusive_budgets=(d+)")

env = os.environ.copy()
env["CRUCIBLE_PROOF_PROFILE"] = "calls"
env["NO_COLOR"] = "1"

def check(exe, label):
    text, diagnostic = cases[label]
    with tempfile.TemporaryDirectory(prefix="native-counted-affine-profile-") as directory:
        root = Path(directory)
        (root / "probe.cb").write_text(text, encoding="utf-8")
        manifest = root / "cinnabar.yaml"
        manifest.write_text(
            'version: "2026.12"
'
            'compiler: ' + json.dumps(exe.as_posix()) + '
'
            'default_target: probe
'
            'platforms:
  host:
    triple: host
    inherit-target-types: true
'
            '  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
'
            'profiles:
  debug:
    optimization: O0
    proofs: true
'
            'targets:
  probe:
    type: static
    entry: probe.cb
'
            '  windows:
    type: static
    entry: '
            + json.dumps((repo / "libs/windows/main.cb").as_posix()) + '
'
            '  clib:
    type: interface
    entry: '
            + json.dumps((repo / "libs/clib/main.cb").as_posix()) + '
',
            encoding="utf-8",
        )
        started = time.perf_counter()
        result = subprocess.run([str(exe), "--batch", "check", str(manifest), "probe"],
                                cwd=root, env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        elapsed = time.perf_counter() - started
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        if diagnostic is None:
            assert result.returncode == 0, (label, exe.name, output)
        else:
            assert result.returncode == 1 and "CAT1010" in output and diagnostic in output.lower(), (
                label, exe.name, output)
        if label == "profile":
            calls = profile.findall(output)
            roots = root_profile.findall(output)
            assert len(calls) == 1 and len(roots) == 1, (label, output)
            print(exe.name, label, f"wall={elapsed:.3f}s", "calls/self_us/budgets", calls[0],
                  "root_calls/us/budgets", roots[0], flush=True)
            return (calls[0][0], calls[0][2], roots[0][0], roots[0][2])
        print(exe.name, label, "PASS", flush=True)

parity = None
for compiler in compilers + list(reversed(compilers)):
    result = check(compiler, "profile")
    if parity is None:
        parity = result
    assert result == parity, ("proof-work parity", compiler, result, parity)
if "--profile-only" not in sys.argv:
    for compiler in compilers:
        for label in cases:
            if label != "profile":
                check(compiler, label)
