"""Counted views retain actual backing provenance and reject invalid reads."""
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
preamble = '''include <std>;
import <std::string>;
import <std::hash>;
'''
def program(body):
    return preamble + 'fn main(i32 argc, char** argv) -> i32 {\n' + body + '\n    return 0;\n}\n'
cases = [
    ('owning_view', program('''
    std::string text;
    @text.append("abc", 3) ?? { case void: yield; default: return 0; };
    std::string_view view(text);
    std::string_view same("abc", 3);
    std::string_view prefix("ab", 2);
    std::string_view suffix("bc", 2);
    if (!view.equals(same) || !view.starts_with(prefix) || !view.ends_with(suffix)) { return 1; }
    if (std::hash(text) != std::hash(same)) { return 2; }
    std::string empty;
    std::string_view empty_view(empty);
    if (!empty_view.empty() || !empty_view.equals(std::string_view()) || std::hash(empty) != std::hash(empty_view)) { return 3; }
    '''), None),
    ('terminated_append_concat', program('''
    std::string text;
    @text.append("abc") ?? { case void: yield; default: return 0; };
    std::string combined = text.concat("def") ?? { case std::string value: yield $value; default: return 0; };
    if (!combined.view().equals(std::string_view("abcdef"))) { return 1; }
    '''), None),
    ('unterminated_append', program('''
    std::string text;
    char[2] bytes;
    bytes[0] = 'a';
    bytes[1] = 'b';
    @text.append(&bytes[0]) ?? { case void: yield; default: return 0; };
    '''), ('no proved null terminator',)),
    ('unterminated_concat', program('''
    std::string text;
    @text.append("a") ?? { case void: yield; default: return 0; };
    char[2] bytes;
    bytes[0] = 'a';
    bytes[1] = 'b';
    std::string combined = text.concat(&bytes[0]) ?? { case std::string value: yield $value; default: return 0; };
    '''), ('no proved null terminator',)),
    ('oversized_view', program('''
    mut char[2] bytes;
    bytes[0] = 'a';
    bytes[1] = 'b';
    std::string_view view(&bytes[0], 3);
    std::string_view other("abc", 3);
    if (view.equals(other)) { return 1; }
    '''), ('bounds', 'proven region', 'initialized', 'proven available')),
    ('stale_view', program('''
    std::string text;
    @text.append("abc", 3) ?? { case void: yield; default: return 0; };
    std::string_view previous(text);
    @text.reserve(64) ?? { case void: yield; default: return 0; };
    return (i32)std::hash(previous);
    '''), ('invalidated lifetime', 'invalid region')),
    ('long_prefix', program('''
    std::string_view first("''' + 'a'*96 + '''", 96);
    std::string_view second("''' + 'a'*80 + '''", 80);
    if (!first.starts_with(second)) { return 5; }
    '''), None),
]
for name, code, diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix='string-view-proof-' + name) as work:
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
