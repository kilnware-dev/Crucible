"""Phase-specific overload identities persist through source-backed CBI and edits."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[4]
with tempfile.TemporaryDirectory(prefix="crucible-phase-cbi-") as temporary:
    root = pathlib.Path(temporary)
    (root / "cinnabar.yaml").write_text('''version: "2026.12"
project:
  name: PhaseLibrary
targets:
  api:
    type: static
    entry: library.cb
  app:
    type: executable
    entry: app.cb
''')
    (root / "library.cb").write_text('''module api {
export meta fn choose(i32 value) -> i32 { return value + 1; }
export exec fn choose(i32 value) -> i32 { return value + 10; }
}
''')
    (root / "app.cb").write_text('''include <api>;
import <api>;
meta const i32 A = choose(4);
fn main(i32 argc, char** argv) -> i32 {
    if (A == 5 && choose(4) == 14 && meta choose(4) == 5) { return 0; }
    return 1;
}
''')
    build = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                           cwd=root, capture_output=True, text=True, timeout=90)
    assert build.returncode == 0, (build.stdout, build.stderr)
    executable = root / ".build/debug/app"
    if sys.platform == "win32":
        executable = executable.with_suffix(".exe")
    result = subprocess.run([str(executable)], cwd=root, capture_output=True, timeout=10)
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
    print("PASS distinct meta and exec overloads survive CBI import")

sys.path.insert(0, str(repo / "tests"))
from shell_runner import Shell
with tempfile.TemporaryDirectory(prefix="crucible-phase-replay-") as temporary:
    root = pathlib.Path(temporary)
    (root / "cinnabar.yaml").write_text('''version: "2026.12"
project:
  name: PhaseReplay
default_target: app
targets:
  app:
    entry: app.cb
''')
    source = root / "app.cb"
    executable = root / ".build/debug/app"
    if sys.platform == "win32":
        executable = executable.with_suffix(".exe")
    def text(value):
        return f'''meta fn choose() -> i32 {{ return {value}; }}
fn main(i32 argc, char** argv) -> i32 {{ return meta choose(); }}
'''
    source.write_text(text(4))
    with Shell([str(compiler), "--plain", "--no-lsp", "--incremental-native", str(root / "cinnabar.yaml")], root, timeout=90) as shell:
        for index, value in enumerate((4, 5, 4)):
            offset = len(shell.output()) if index else 0
            if index:
                source.write_text(text(value))
            output = shell.wait_for(lambda data: b"[app] Build succeeded" in data or b"[app] Build failed" in data,
                                    start=offset)
            assert b"[app] Build succeeded" in output, output
            result = subprocess.run([str(executable)], cwd=root, timeout=10)
            assert result.returncode == value, (result.returncode, value)
    print("PASS edit of meta definition refreshes caller's folded result")
