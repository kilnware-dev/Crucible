"""Check-only witnesses for writes into already initialized owned scratch.

Run with an immutable PC compiler; no executable runs or full test suite.
"""
import json
import pathlib
import subprocess
import sys
import tempfile

exe = pathlib.Path(sys.argv[1]).resolve(strict=True)
repo = pathlib.Path(__file__).resolve().parents[4]
prefix = """include <clib>; import <clib>;
export fn probe(usize count) {
    if (count < 128 || count > 1000) { return; }
    mut char* scratch = (mut char*)clib::malloc(count);
    if (scratch == nullptr) { return; }
    for (usize index = 0; index < count; ++index) { new char(void) @ (scratch + index); }
    clib::memset(scratch, 65, count);
    u32 preserved = 7;
    for (usize index = 0; index < count; ++index) { scratch[index] = 'B'; }
"""
finish = """
    char last = scratch[count - 1];
    discard last;
    if (preserved != 7) { i32* bad = nullptr; discard *bad; }
    for (usize index = 0; index < count; ++index) { discard $scratch[index]; }
    clib::free(scratch);
}
"""
cases = [
    (
        "initialized_counted_write",
        prefix + finish,
        True,
        None,
    ),
    (
        "future_out_of_bounds",
        prefix.replace("index < count; ++index) { scratch[index]", "index <= count; ++index) { scratch[index]") + finish,
        False,
        None,
    ),
    (
        "uninitialized_prefix",
        prefix.replace("    clib::memset(scratch, 65, count);\n", "")
              .replace("index < count; ++index) { scratch[index]", "index < count - 1; ++index) { scratch[index]") + finish,
        False,
        None,
    ),
    (
        "forgotten_element_value",
        prefix + finish.replace("    char last = scratch[count - 1];", "    if (scratch[0] != 'A') { i32* bad = nullptr; discard *bad; }\n    char last = scratch[count - 1];"),
        False,
        None,
    ),
    (
        "ownership_debt_survives_write_induction",
        prefix + finish.replace("    for (usize index = 0; index < count; ++index) { discard $scratch[index]; }\n    clib::free(scratch);\n", ""),
        False,
        None,
    ),
]

def check(label, source, accepted, expected_fragment):
    with tempfile.TemporaryDirectory(prefix="crucible-initialized-prefix-write-") as directory:
        root = pathlib.Path(directory)
        (root / "probe.cb").write_text(source, encoding="utf-8")
        manifest = root / "cinnabar.yaml"
        manifest.write_text(
            'version: "2026.12"\n'
            'compiler: ' + json.dumps(exe.as_posix()) + '\n'
            'default_target: probe\n'
            'platforms:\n  host:\n    triple: host\n    inherit-target-types: true\n'
            '  windows:\n    triple: x86_64-pc-windows-msvc\n    types:\n      - std::platform::Windows\n'
            'profiles:\n  debug:\n    optimization: O0\n    proofs: true\n'
            'targets:\n  probe:\n    type: static\n    entry: probe.cb\n'
            '  clib:\n    type: interface\n    entry: '
            + json.dumps((repo / "libs/clib/main.cb").as_posix()) + '\n',
            encoding="utf-8",
        )
        result = subprocess.run(
            [str(exe), "--batch", "check", str(manifest), "probe"],
            cwd=root, stdin=subprocess.DEVNULL, capture_output=True, timeout=60,
        )
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        ok = result.returncode == 0 if accepted else result.returncode == 1 and "CAT1010" in output
        if expected_fragment:
            ok = ok and expected_fragment in output
        assert ok, f"{label}: exit {result.returncode}\n{output}"
        print(f"PASS {label}: {'accepted' if accepted else 'rejected as required'}", flush=True)

for case in cases:
    if len(sys.argv) == 2 or case[0] in sys.argv[2:]:
        check(*case)
