"""A saved leaf edit selectively invalidates its native unit and importer."""
import pathlib
import re
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell

compiler = pathlib.Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="crucible-native-incremental-") as temporary:
    root = pathlib.Path(temporary)
    manifest = root / "cinnabar.yaml"
    manifest.write_text('version: "2026.12"\nprofiles:\n  debug:\n    optimization: O2\n'
                        '    proofs: false\n    debug: false\ntargets:\n  app:\n    entry: main.cb\n')
    source = root / "main.cb"
    # C ABI symbol names are stable and each hashes to a distinct shard.
    source.write_text('extern "C" fn leaf() -> i32 { return 7; }\n'
                      'extern "C" fn other() -> i32 { return 4; }\n'
                      'extern "C" fn third() -> i32 { return 3; }\n'
                      'fn main(i32 argc, char** argv) -> i32 { return leaf() + other() + third(); }\n')

    def counts(shell):
        stats = shell.command("stats app")
        def value(key):
            return int(re.search(key + rb"=(\d+)", stats).group(1))
        return tuple(value(key) for key in (b"native_units_compiled", b"native_units_reused", b"native_units_total"))

    with Shell([str(compiler), "--plain", "--no-lsp", "--incremental-native", str(manifest)], root, 60) as shell:
        shell.wait_for(lambda data: b"[app] Build succeeded" in data)
        compiled, reused, total = counts(shell)
        assert compiled == total and total >= 4 and reused == 0, (compiled, reused, total)
        assert b"Process exited with code 14" in shell.command("run --inline app")
        before = len(shell.output())
        source.write_text(source.read_text().replace("return 7;", "return 8;"))
        shell.wait_for(lambda data: b"[app] Build succeeded" in data, start=before)
        compiled, reused, current_total = counts(shell)
        assert current_total == total and compiled == 2 and reused == total - 2, (compiled, reused, current_total)
        assert b"Process exited with code 15" in shell.command("run --inline app")
        assert counts(shell) == (compiled, reused, current_total)
        assert shell.finish().returncode == 0
print(f"PASS native leaf edit recompiles owner and importer only (2/{total} units), correct linked Run")
