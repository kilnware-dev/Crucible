"""Conservative source-file native fragments with actual O0 debug metadata."""
import hashlib
import pathlib
import re
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell

compiler = pathlib.Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory(prefix="crucible-native-debug-retained-") as directory:
    root = pathlib.Path(directory)
    manifest = root / "cinnabar.yaml"
    manifest.write_text(
        'version: "2026.12"\ndefault_target: app\nprofiles:\n  debug:\n'
        '    optimization: O0\n    proofs: false\n    debug: true\n    tests: false\ntargets:\n  app:\n'
        '    type: executable\n    entry: main.cb\n'
    )
    # Select a different physical debug bucket deterministically even when
    # the temporary directory changes between platforms/runs.
    directories = {str(root), str(root.resolve()), root.as_posix(), root.resolve().as_posix()}
    def bucket(directory, name):
        return hashlib.sha256(f"debug-file:{directory}/{name}".encode()).digest()[0] % 128
    name = next(f"helper{i}.cb" for i in range(128)
                if all(bucket(directory, f"helper{i}.cb") != bucket(directory, "main.cb")
                       for directory in directories))
    source = root / name
    source.write_text('export fn helper(i32 input) -> i32 {\n'
                      '    i32 doubled = input * 2;\n    return doubled + 3;\n}\n')
    (root / "main.cb").write_text(
        f'include "{name}";\nimport "{name}";\n'
        'fn main(i32 argc, char** argv) -> i32 {\n'
        '    i32 original = argc + 4;\n    i32 value = helper(original);\n'
        '    return value;\n}\n')
    with Shell([str(compiler), "--plain", "--no-lsp", "--incremental-native", str(manifest)],
               root, timeout=90) as shell:

        def wait(start=0):
            report = shell.wait_for(
                lambda data: b"[app] Build succeeded" in data or b"[app] Build failed" in data,
                start=start,
            )
            assert b"[app] Build succeeded" in report, report

        def verify(expected):
            result = shell.command("run --inline app")
            assert f"Process exited with code {expected}".encode() in result, result
            artifact = root / ".build/debug" / ("app.exe" if sys.platform == "win32" else "app")
            data = artifact.read_bytes()
            if sys.platform == "win32":
                index = data.find(b"RSDS")
                assert index >= 0, "PE debug directory has no CodeView record"
                name = data[index + 24:data.index(b"\0", index + 24)].decode()
                pdb = pathlib.Path(name)
                if not pdb.is_absolute():
                    pdb = artifact.parent / pdb.name
                assert pdb.is_file() and pdb.stat().st_size > 0, pdb
            elif sys.platform.startswith("linux"):
                assert b".debug_info\0" in data and b".debug_line\0" in data

        def stats():
            report = shell.command("stats app").decode(errors="replace")
            return tuple(int(re.search(key + r"=(\d+)", report).group(1)) for key in
                         ("native_units_total", "native_units_compiled", "native_units_reused"))

        wait()
        verify(13)
        cold = stats()
        assert cold == (2, 2, 0), cold
        before = len(shell.output())
        source.write_text(source.read_text().replace("doubled + 3", "doubled + 4"))
        wait(before)
        verify(14)
        edit = stats()
        assert edit == (2, 1, 1), edit
        print("O0 debug retained two source-file fragments, recompiles edited source only", edit, flush=True)
        assert shell.finish().returncode == 0
