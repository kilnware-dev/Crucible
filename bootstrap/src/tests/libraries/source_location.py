"""Call-site source location, including defaults across a compiled interface."""
import pathlib
import shutil
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[4]

with tempfile.TemporaryDirectory(prefix="crucible-source-location-") as directory:
    root = pathlib.Path(directory)
    shutil.copyfile(repo / "libs/std/source_location.cb", root / "source_location.cb")
    (root / "library.cb").write_text(
        'module location_api { include "source_location.cb"; import "source_location.cb"; }'
    )
    (root / "cinnabar.yaml").write_text('''version: "2026.12"
project:
  name: SourceLocation
default_target: app
targets:
  location_api:
    type: static
    entry: library.cb
  app:
    entry: app.cb
''')
    source = '''include <location_api>;
import <location_api>;
extern "C" fn strcmp(char* first, char* second) -> i32;

fn capture(std::source_location location = std::source_location::current()) -> std::source_location {
    return location;
}

fn elsewhere() -> std::source_location {
    return capture();
}

fn main(i32 argc, char** argv) -> i32 {
    std::source_location first = capture();
    std::source_location second = capture();
    std::source_location direct = std::source_location::current();
    std::source_location nested = elsewhere();
    if (first.line() != @FIRST_LINE || first.column() != @FIRST_COLUMN) { return 1; }
    if (second.line() != @SECOND_LINE || second.column() != @SECOND_COLUMN) { return 2; }
    if (direct.line() != @DIRECT_LINE || direct.column() != @DIRECT_COLUMN) { return 3; }
    if (nested.line() != @NESTED_LINE || nested.column() != @NESTED_COLUMN) { return 4; }
    if (strcmp(first.file_name(), "@FILE") != 0 || strcmp(first.function_name(), "main") != 0) { return 5; }
    if (strcmp(nested.file_name(), "@FILE") != 0 || strcmp(nested.function_name(), "elsewhere") != 0) { return 6; }
    std::source_location specified = capture(first);
    if (specified.line() != first.line() || specified.column() != first.column()) { return 7; }
    return 0;
}
'''
    for label, fragment, name in (
        ("FIRST", "first = capture()", "capture()"),
        ("SECOND", "second = capture()", "capture()"),
        ("DIRECT", "direct = std::source_location::current()", "std::source_location::current()"),
        ("NESTED", "return capture();", "capture()"),
    ):
        for index, line in enumerate(source.splitlines(), start=1):
            if fragment in line:
                source = source.replace("@" + label + "_LINE", str(index))
                source = source.replace("@" + label + "_COLUMN", str(line.index(name) + 1))
                break
        else:
            raise AssertionError(fragment)
    file_name = str((root / "app.cb").resolve()).replace("\\", "\\\\").replace('"', '\\"')
    (root / "app.cb").write_text(source.replace("@FILE", file_name))
    build = subprocess.run(
        [str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
        cwd=root, capture_output=True, text=True, timeout=60,
    )
    assert build.returncode == 0, (build.stdout, build.stderr)
    executable = root / ".build/debug/app"
    if sys.platform == "win32":
        executable = executable.with_suffix(".exe")
    result = subprocess.run([str(executable)], cwd=root, capture_output=True, timeout=10)
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
    print("PASS source location records the caller with imported defaults, distinct sites, and explicit overrides")

# A body edit before an untouched caller can change its source line even if
# the byte offsets do not move. A retained semantic/native image must not
# reuse that caller's old coordinate.
sys.path.insert(0, str(repo / "tests"))
from shell_runner import Shell

with tempfile.TemporaryDirectory(prefix="crucible-location-replay-") as directory:
    root = pathlib.Path(directory)
    (root / "cinnabar.yaml").write_text('''version: "2026.12"
project:
  name: LocationReplay
default_target: app
targets:
  app:
    entry: app.cb
''')
    source = root / "app.cb"
    def text(previous):
        return (
            'extern "intrinsic" fn source_location_line() -> usize;\n'
            f'fn previous() -> i32 {{ {previous} }}\n'
            'fn locate() -> usize { return source_location_line(); }\n'
            'fn main(i32 argc, char** argv) -> i32 { return (i32)locate() + previous() - 1; }\n'
        )
    cases = [("return 1;", 3), ("return\n1;", 4), ("return 1;", 3)]
    source.write_text(text(cases[0][0]))
    executable = root / ".build/debug/app"
    if sys.platform == "win32":
        executable = executable.with_suffix(".exe")
    with Shell([str(compiler), "--plain", "--no-lsp", "--incremental-native",
                str(root / "cinnabar.yaml")], root, timeout=90) as shell:
        for index, (body, expected) in enumerate(cases):
            offset = len(shell.output()) if index else 0
            if index:
                source.write_text(text(body))
            output = shell.wait_for(
                lambda data: b"[app] Build succeeded" in data or b"[app] Build failed" in data,
                start=offset,
            )
            assert b"[app] Build succeeded" in output, output
            result = subprocess.run([str(executable)], cwd=root, capture_output=True, timeout=10)
            assert result.returncode == expected, (expected, result.returncode, result.stdout, result.stderr)
    print("PASS retained compilation refreshes source coordinates across a same-length edit")
