"""Test the actual portable Windows quoting and counted native-length guard."""
import pathlib, subprocess, tempfile, sys
comp=pathlib.Path(sys.argv[1]).resolve(); repo=pathlib.Path(__file__).resolve().parents[4]
platform="Windows" if sys.platform=="win32" else "Linux"
triple="x86_64-pc-windows-msvc" if sys.platform=="win32" else "x86_64-unknown-linux-gnu"
manifest=f'''version: "2026.12"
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
      - "{(repo/'libs').as_posix()}"
'''
source=(repo/'libs/std/platform/win32/process.cb').read_text()
start=source.index('    fn append_process_argument(')
end=source.index('    fn windows_absolute_executable',start)
preamble='''include <std>;
import <std::string>;
import <std::error>;
import <std::limits>;
import <std::process>;
namespace std {
''' + source[start:end].replace('append_process_argument(','append_process_argument_probe(')
guard_start=source.index('        if (text.size() > (usize)i32::max)')
guard_end=source.index('        i32 count = win32::MultiByteToWideChar',guard_start)
# The native API itself is not stubbed: exercise its exact counted-length
# guard independently, and leave the Windows integration to native hosts.
preamble += '    fn checked_text_length(string_view text) -> i32 | process_failure {\n'+source[guard_start:guard_end]+'''        return length;
    }
}
'''
sample=[
 b'',b'x',b'hello world',bytes([34]),bytes([92]),bytes([92,92]),
 bytes([92,34]),bytes([92,92,34]),bytes([92,92,92,34]),
 bytes([34,92]), bytes([97,92,92,98]),bytes([97,92,34,98,92]),
 b'path'+bytes([92])*8, bytes([92])*12+bytes([34])+b'x',
 b'a'+bytes([34,34,92,34,92,92,92])+b'z'
]
def reference(data):
    out=bytearray([34]); pending=0
    for value in data:
        if value==92:
            pending+=1; continue
        out.extend([92]*(pending*2+1 if value==34 else pending))
        pending=0;out.append(value)
    out.extend([92]*(pending*2));out.append(34)
    return bytes(out)
def build_source():
    lines=['fn main(i32 argc, char** argv) -> i32 {']
    for number,data in enumerate(sample):
        lines.append('    {')
        expected=reference(data)
        if data:
            lines.append(f'        mut char[{len(data)}] input;')
            for i,value in enumerate(data):lines.append(f'        input[{i}] = (char){value};')
            lines.append(f'        std::string_view argument(&input[0], {len(data)});')
        else:lines.append('        std::string_view argument;')
        lines.extend(['        std::string command;', '        std::append_process_argument_probe(@command, argument) ?? { case void: yield; default: return 100; };'])
        lines.append(f'        mut char[{len(expected)}] expected;')
        for i,value in enumerate(expected):lines.append(f'        expected[{i}] = (char){value};')
        lines.append(f'        std::string_view wanted(&expected[0], {len(expected)});')
        lines.append('        std::string_view actual(command);')
        lines.append(f'        if (!actual.equals(wanted)) {{ return {number+1}; }}')
        lines.append('    }')
    lines.extend(['''
    std::string_view largest(nullptr, (usize)i32::max);
    i32 length = std::checked_text_length(largest) ?? {
        case i32 value: yield value;
        default: return 90;
    };
    if (length != i32::max) { return 91; }
    std::string_view too_large(nullptr, (usize)i32::max + 1);
    std::process_failure large = std::checked_text_length(too_large) ?? {
        case std::process_failure failure: yield failure;
        default: return 92;
    };
    if (large.kind != std::process_failure_kind::argument_limit) { return 93; }
    std::string_view overflowed(nullptr, usize::max);
    std::process_failure maximum = std::checked_text_length(overflowed) ?? {
        case std::process_failure failure: yield failure;
        default: return 94;
    };
    if (maximum.kind != std::process_failure_kind::argument_limit) { return 95; }
''','    return 0;','}'])
    return preamble+'\n'.join(lines)
cases=[
    ('native_quoting_and_length_guard',build_source(),None),
    ('oversized_argument',preamble+"""fn main(i32 argc, char** argv) -> i32 {
        std::string command;
        std::string_view argument("abc", 5);
        std::append_process_argument_probe(@command, argument) ?? { case void: yield; default: return 0; };
        return 0;
    }""",('bounds','outside the proven region','available')),
    ('aliased_argument_reallocation',preamble+"""fn main(i32 argc, char** argv) -> i32 {
        std::string command;
        @command.append("abc", 3) ?? { case void: yield; default: return 0; };
        std::string_view argument(command);
        std::append_process_argument_probe(@command, argument) ?? { case void: yield; default: return 0; };
        return 0;
    }""",('invalidated lifetime','invalid region')),
]
for name,body,diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix='win32-process-argument-' + name) as work:
        p=pathlib.Path(work)
        (p/'cinnabar.yaml').write_text(manifest)
        (p/'main.cb').write_text(body)
        result=subprocess.run([str(comp),'--batch','build',str(p/'cinnabar.yaml'),'app'],
            text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        binaries=list((p/'.build/checked').rglob('app.exe' if sys.platform=='win32' else 'app'))
        if diagnostics:
            assert result.returncode!=0 and 'CAT1010' in result.stdout, (name,result.stdout)
            assert any(diag in result.stdout for diag in diagnostics), (name,result.stdout)
            assert not binaries, (name,binaries)
        else:
            assert result.returncode==0 and len(binaries)==1, (name,result.stdout)
            assert subprocess.run([str(binaries[0])],timeout=10).returncode==0,name
        print(name,'PASS',flush=True)
