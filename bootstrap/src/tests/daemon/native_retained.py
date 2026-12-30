"""Certified semantic and raw LLVM body replay through the actual resident build/run path."""
import pathlib
import re
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell

compiler = pathlib.Path(sys.argv[1]).resolve()

for optimization in ("O0", "O2"):
    with tempfile.TemporaryDirectory(prefix="crucible-native-retained-") as directory:
        root = pathlib.Path(directory)
        manifest = root / "cinnabar.yaml"
        manifest.write_text(
            'version: "2026.12"\ndefault_target: app\nprofiles:\n  debug:\n'
            f'    optimization: {optimization}\n'
            '    proofs: false\n    debug: false\n    tests: false\ntargets:\n  app:\n'
            '    type: executable\n    entry: main.cb\n'
        )
        source = root / "main.cb"

        def text(body, message="native alpha", signature=False, unused=True):
            parameters = "i32 x, i32 y" if signature else "i32 x"
            call = "leaf(argc, 1)" if signature else "leaf(argc)"
            return (
                'extern "C" fn puts(char* text) -> i32;\n'
                f'fn leaf({parameters}) -> i32 {{ {body} }}\n'
                'fn other(i32 x) -> i32 { return x + 4; }\n'
                f'fn message(i32 x) -> i32 {{ discard puts("{message}"); return x + 2; }}\n'
                + ('fn unused(i32 x) -> i32 { return x + 99; }\n' if unused else '')
                + f'fn main(i32 argc, char** argv) -> i32 {{ return {call} + other(argc) + message(argc); }}\n'
            )

        source.write_text(text("return x + 1;"))
        with Shell([str(compiler), "--plain", "--no-lsp", "--incremental-native", str(manifest)],
                   root, timeout=90) as shell:

            def wait(start=0):
                report = shell.wait_for(
                    lambda data: b"[app] Build succeeded" in data or b"[app] Build failed" in data,
                    start=start,
                )
                return b"[app] Build succeeded" in report

            def verify(expected, message=b"native alpha"):
                report = shell.command("run --inline app")
                assert f"Process exited with code {expected}".encode() in report, report
                assert message in report, report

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

            def edit(payload, expected, message=b"native alpha"):
                before = len(shell.output())
                source.write_text(payload)
                assert wait(before), shell.output()
                verify(expected, message)
                result = stats()
                print(optimization, result, flush=True)
                return result

            assert wait(), shell.output()
            verify(10)
            cold = stats()
            assert cold["native_units_materialized"] == cold["native_units_total"] > 1, cold
            assert cold["native_replayed_bodies"] == 0, cold
            for body, expected in (
                ("return (x + 1) + 1;", 11),
                ("if (x == 1) { return x + 3; } return x + 2;", 12),
            ):
                changed = edit(text(body), expected)
                assert changed["native_replayed_bodies"] == 1, changed
                assert changed["native_projection_used"] == 0, changed
                assert 0 < changed["native_units_materialized"] < changed["native_units_total"], changed
                assert changed["native_units_reused"] > 0, changed

            # Both same-size data edits and variable-length literal storage
            # changes are exact dirty native globals, not a full projection.
            body = "if (x == 1) { return x + 3; } return x + 2;"
            for message in ("native bravo", "native beta with more bytes"):
                changed = edit(text(body, message=message), 12, message.encode())
                assert changed["native_replayed_bodies"] == 1, changed
                assert changed["native_projection_used"] == 0, changed
                assert 0 < changed["native_units_materialized"] < changed["native_units_total"], changed

            # Signature changes and removal of a complete definition cannot
            # consume a stale semantic/native declaration certificate.
            changed = edit(text("return x + y + 3;", signature=True), 13)
            assert changed["native_replayed_bodies"] == 0, changed
            changed = edit(text("return x + y + 3;", signature=True, unused=False), 13)
            assert changed["native_replayed_bodies"] == 0, changed

            # Failed source is not published as if it were the current edit.
            artifact = root / ".build/debug" / ("app.exe" if sys.platform == "win32" else "app")
            published = artifact.read_bytes()
            offset = len(shell.output())
            source.write_text(text("return +;", signature=True, unused=False))
            assert not wait(offset)
            assert artifact.read_bytes() == published
            assert shell.finish().returncode == 0

print("Retained native O0/O2 variable-length, literal, signature and deletion proof PASS", flush=True)
