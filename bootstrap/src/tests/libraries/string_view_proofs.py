"""Check real source-provider string views and CLI aliases under memory proofs."""
import pathlib
import shutil
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[4]
manifest = '''version: "2026.12"
project:
  name: StringViewProof
platforms:
  host:
    triple: host
    inherit-target-types: true
  linux:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
defaults:
  platform: host
  profile: checks
profiles:
  checks:
    optimization: O0
    proofs: true
providers:
  - type: directory
    path: libraries
targets:
  app:
    type: executable
    entry: app.cb
'''
string_view = 'include <std>; import <std::string_view>;\n'
nullable_wrapper = '''fn length(char* data) -> usize {
    if (data == nullptr) { return 0; }
    std::string_view text(data);
    return text.size();
}
'''
cli = 'include <std>; import <std::cli>; import <std::string_view>;\n'
cases = {
    'literal': (string_view + '''fn main(i32 argc, char** argv) -> i32 {
    std::string_view text("hello");
    return (i32)text.size() - 5;
}''', None),
    'embedded_zero': (string_view + r'''fn main(i32 argc, char** argv) -> i32 {
    std::string_view text("ab\0cd");
    return (i32)text.size() - 2;
}''', None),
    'initialized_array': (string_view + '''fn main(i32 argc, char** argv) -> i32 {
    char[3] data;
    data[0] = (char)65;
    data[1] = (char)66;
    data[2] = (char)0;
    std::string_view text(&data[0]);
    return (i32)text.size() - 2;
}''', None),
    'nullable_wrapper': (string_view + nullable_wrapper + '''fn main(i32 argc, char** argv) -> i32 {
    return (i32)length("hey") - 3 + (i32)length(nullptr);
}''', None),
    'uninitialized_before_terminator': (string_view + '''include <clib>; import <clib>;
fn main(i32 argc, char** argv) -> i32 {
    mut void* storage = clib::malloc(2);
    if (storage == nullptr) { return 0; }
    mut char* data = (mut char*)storage;
    new char(void) @ (data);
    new char() @ (data + 1);
    std::string_view text(data);
    discard $data[1];
    discard $data[0];
    clib::free(storage);
    return (i32)text.size();
}''', 'initialized bytes'),
    'terminator_overwritten': (string_view + nullable_wrapper + '''fn main(i32 argc, char** argv) -> i32 {
    char[2] data;
    data[0] = (char)65;
    data[1] = (char)0;
    usize first = length(&data[0]);
    data[1] = (char)66;
    return (i32)(first + length(&data[0]));
}''', 'no proved null terminator'),
    'no_terminator': (string_view + '''fn main(i32 argc, char** argv) -> i32 {
    char[2] data;
    data[0] = (char)65;
    data[1] = (char)66;
    std::string_view text(&data[0]);
    return (i32)text.size();
}''', 'no proved null terminator'),
    'null': (string_view + '''fn main(i32 argc, char** argv) -> i32 {
    std::string_view text((char*)nullptr);
    return (i32)text.size();
}''', 'requires proved readable null-terminated'),
    'stale': (string_view + '''fn main(i32 argc, char** argv) -> i32 {
    char* pointer = nullptr;
    {
        char[2] data;
        data[0] = (char)65;
        data[1] = (char)0;
        pointer = &data[0];
    }
    std::string_view text(pointer);
    return (i32)text.size();
}''', 'requires live readable storage containing a terminator'),
    'wrapper_no_terminator': (string_view + nullable_wrapper + '''fn main(i32 argc, char** argv) -> i32 {
    char[1] data;
    data[0] = (char)65;
    return (i32)length(&data[0]);
}''', 'no proved null terminator'),
    'cli_alias': (cli + '''using flag_t = std::cli::flag<bool, "--help", "help", false, "-h">;
fn main(i32 argc, char** argv) -> i32 {
    flag_t flag;
    return (i32)flag.cli_alias().size() - 2;
}''', None),
    'cli_null_alias': (cli + '''using flag_t = std::cli::flag<bool, "--help", "help">;
fn main(i32 argc, char** argv) -> i32 {
    flag_t flag;
    return (i32)flag.cli_alias().size();
}''', None),
}
for char_type, view_type in [('wchar', 'wstring_view'), ('dchar', 'dstring_view')]:
    cases[view_type] = (string_view + f'''fn main(i32 argc, char** argv) -> i32 {{
    {char_type}[3] data;
    data[0] = ({char_type})65;
    data[1] = ({char_type})66;
    data[2] = ({char_type})0;
    std::{view_type} text(&data[0]);
    return (i32)text.size() - 2;
}}''', None)

with tempfile.TemporaryDirectory(prefix='crucible-string-view-proofs-') as temporary:
    base = pathlib.Path(temporary)
    for name, (source, expected) in cases.items():
        case = base / name
        case.mkdir()
        shutil.copytree(repo / 'libs', case / 'libraries')
        (case / 'cinnabar.yaml').write_text(manifest)
        (case / 'app.cb').write_text(source)
        result = subprocess.run([str(compiler), '--batch', 'build', 'cinnabar.yaml', 'app'],
                                cwd=case, capture_output=True, text=True, timeout=90)
        output = result.stdout + result.stderr
        executable = case / '.build/checks' / ('app.exe' if sys.platform == 'win32' else 'app')
        if expected is None:
            assert result.returncode == 0 and executable.exists(), (name, output)
            result = subprocess.run([str(executable)], cwd=case, capture_output=True, text=True, timeout=10)
            assert result.returncode == 0, (name, result.returncode, result.stdout, result.stderr)
        else:
            assert (result.returncode != 0 and 'CAT1010' in output and expected in output
                    and not executable.exists()), (name, output)
        print('PASS', name, flush=True)
