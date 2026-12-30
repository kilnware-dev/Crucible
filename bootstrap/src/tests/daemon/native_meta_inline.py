"""Mandatory native fragment body imports, callable identity, and recursive boundaries."""
import pathlib
import re
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell

compiler = pathlib.Path(sys.argv[1]).resolve()

for optimization in ("O0", "O2"):
    with tempfile.TemporaryDirectory(prefix="crucible-native-meta-inline-") as directory:
        root = pathlib.Path(directory)
        manifest = root / "cinnabar.yaml"
        manifest.write_text(
            'version: "2026.12"\ndefault_target: app\nprofiles:\n  debug:\n'
            f'    optimization: {optimization}\n'
            '    proofs: false\n    debug: false\n    tests: false\ntargets:\n  app:\n'
            '    type: executable\n    entry: main.cb\n'
        )
        source = root / "main.cb"

        def text(inner_body):
            return (
                f'meta inline fn inner(i32 x) -> i32 {{ {inner_body} }}\n'
                'meta inline fn outer(i32 x) -> i32 { return inner(x) + 2; }\n'
                'fn middle(i32 x) -> i32 { return outer(x); }\n'
                'meta inline fn recursive(i32 x) -> i32 {\n'
                '    if (x == 0) { return 0; }\n'
                '    return recursive(x - 1) + 1;\n'
                '}\n'
                'using callback = (fn(i32) -> i32)*;\n'
                'fn main(i32 argc, char** argv) -> i32 {\n'
                '    callback invoke = &outer;\n'
                '    return middle(5) + invoke(1) + recursive(2);\n'
                '}\n'
            )

        source.write_text(text("return x + 4;"))
        with Shell([str(compiler), "--plain", "--no-lsp", "--incremental-native", str(manifest)],
                   root, timeout=90) as shell:

            def wait(start=0):
                report = shell.wait_for(
                    lambda data: b"[app] Build succeeded" in data or b"[app] Build failed" in data,
                    start=start,
                )
                assert b"[app] Build succeeded" in report, report

            def verify(expected):
                report = shell.command("run --inline app")
                assert f"Process exited with code {expected}".encode() in report, report

            def stats():
                report = shell.command("stats app").decode(errors="replace")
                def metric(name):
                    match = re.search(name + r"=(\d+)", report)
                    assert match, report
                    return int(match.group(1))
                names = (
                    "native_units_total", "native_units_materialized", "native_units_compiled",
                    "native_units_reused", "native_replayed_bodies", "native_projection_used",
                )
                return {name: metric(name) for name in names}

            wait()
            verify(20)
            initial = stats()
            assert initial["native_units_total"] > 2, initial
            offset = len(shell.output())
            source.write_text(text("return (x + 4) + 1;"))
            wait(offset)
            verify(22)
            changed = stats()
            assert changed["native_replayed_bodies"] == 1, changed
            assert changed["native_projection_used"] == 0, changed
            assert 0 < changed["native_units_materialized"] < changed["native_units_total"], changed
            assert changed["native_units_reused"] > 0, changed
            print(optimization, changed, flush=True)
            assert shell.finish().returncode == 0

print("Transitive mandatory native inline, pointer identity, recursive boundary proof PASS", flush=True)
