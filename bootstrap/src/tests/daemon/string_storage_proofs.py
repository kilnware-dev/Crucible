"""Actual source-provider string storage and literal/alias lifetime proofs."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repository = pathlib.Path(__file__).resolve().parents[4]
platform = "Windows" if sys.platform == "win32" else "Linux"
triple = "x86_64-pc-windows-msvc" if sys.platform == "win32" else "x86_64-unknown-linux-gnu"
manifest = f'''version: "2026.12"
defaults:
  profile: checked
  platform: native
platforms:
  native:
    triple: {triple}
    types:
      - std::platform::{platform}
profiles:
  checked:
    optimization: O0
    proofs: true
    tests: false
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - "{(repository / "libs").as_posix()}"
'''
literal = '''include <std>;
import <std::string>;
fn main(i32 argc, char** argv) -> i32 {
    std::string text;
    @text.append("abc", 3) ?? { case void: yield; default: return 1; };
    if (text.size() != 3 || text.data()[0] != 'a' || text.data()[2] != 'c' || text.data()[3] != char()) {
        return 2;
    }
    return 0;
}
'''
stale = literal[:literal.index("    if (text.size()")] + '''    char* previous = text.data();
    @text.append("def", 3) ?? { case void: yield; default: return 1; };
    return (i32)previous[0];
}
'''
overread = literal.replace('append("abc", 3)', 'append("abc", 5)')
invalid_write = literal.replace('import <std::string>;', 'import <std::string>;\nimport <std::error>;').replace('    return 0;', '''    mut char& output = @text.at(0) ?? { case mut char& value: yield @value; default: return 2; };
    @text.clear();
    output = 'x';
    return 0;''')
borrowed = literal.replace('    return 0;', '''    char* previous = text.data();
    @text.clear();
    return (i32)previous[0];
    ''')
ended_read = literal.replace('    return 0;', '''    @text.clear();
    return (i32)text.data()[1];''')
aliased_terminator = (repository / 'tests/15_library/containers/string_append_alias_terminator.cb').read_text()
cases = [
    ('literal_append', literal, None),
    ('append_and_reallocate_self_alias', aliased_terminator, None),
    ('literal_source_out_of_bounds', overread, ('bounds', 'initialized')),
    ('stale_alias_after_growth', stale, ('invalidated lifetime', 'object lifetime has ended')),
    ('write_through_ended_code_unit_alias', invalid_write, ('lifetime',)),
    ('borrowed_pointer_after_same_address_reconstruction', borrowed, ('invalidated lifetime of a scalar placement object',)),
    ('read_ended_code_unit', ended_read, ('lifetime', 'initialized')),
]
for name, code, diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix='string-proof-' + name) as work:
        root = pathlib.Path(work)
        config = root / 'cinnabar.yaml'
        config.write_text(manifest)
        (root / 'main.cb').write_text(code)
        result = subprocess.run([str(compiler), '--batch', 'build', str(config), 'app'],
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        binaries = list((root / '.build/checked').rglob('app.exe' if sys.platform == 'win32' else 'app'))
        if diagnostics:
            assert result.returncode != 0 and 'CAT1010' in result.stdout, (name, result.stdout)
            assert any(diagnostic in result.stdout for diagnostic in diagnostics), (name,result.stdout)
            assert not binaries, (name,binaries)
        else:
            assert result.returncode == 0 and len(binaries) == 1, (name,result.stdout)
            assert subprocess.run([str(binaries[0])],timeout=10).returncode == 0, name
        print(name, 'PASS', flush=True)
