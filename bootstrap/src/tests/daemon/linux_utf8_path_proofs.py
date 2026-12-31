"""Prove the actual Linux UTF-8 path validator and run Unicode edge cases."""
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
    type: TYPE
    entry: main.cb
    library-paths:
      - "{(repository / "libs").as_posix()}"
'''
source =(repository / 'libs/std/platform/linux/file.cb').read_text()
start=source.index('    enum class native_utf8_state')
end=source.index('    fn append_file_diagnostic',start)
# Use the actual library function, not a separately maintained implementation.
preamble='''include <std>;
import <std::string>;
namespace local {
''' + source[start:end].replace('string_view path','std::string_view path') + '''}
'''
sample=[
    b'', b'plain ASCII', bytes([0]), bytes([0x7f]), bytes([0x80]), bytes([0xbf]),
    bytes([0xc0,0x80]), bytes([0xc1,0xbf]), bytes([0xc2,0x80]), bytes([0xdf,0xbf]),
    bytes([0xc2]), bytes([0xc2,0x41]), bytes([0xe0,0x9f,0xbf]), bytes([0xe0,0xa0,0x80]),
    bytes([0xe1,0x80,0x80]), bytes([0xed,0x9f,0xbf]), bytes([0xed,0xa0,0x80]),
    bytes([0xef,0xbf,0xbf]), bytes([0xe0,0xa0]), bytes([0xf0,0x8f,0xbf,0xbf]),
    bytes([0xf0,0x90,0x80,0x80]), bytes([0xf1,0x80,0x80,0x80]), bytes([0xf4,0x8f,0xbf,0xbf]),
    bytes([0xf4,0x90,0x80,0x80]), bytes([0xf5,0x80,0x80,0x80]), bytes([0xff]),
    bytes([0xf0,0x90,0x80]), bytes([0xf1,0x80,0x41,0x80]), b'a'*96,
    b'a'*68 + bytes([0xe0,0x9f,0xbf]), ('é😀漢'*15).encode('utf-8')
]
def native_program():
    body=['fn main(i32 argc, char** argv) -> i32 {']
    for number, data in enumerate(sample):
        try:
            data.decode('utf-8'); good=True
        except UnicodeDecodeError:
            good=False
        body.append('    {')
        if data:
            body.append(f'        mut char[{len(data)}] bytes;')
            for index, value in enumerate(data):
                body.append(f'        bytes[{index}] = (char){value};')
            body.append(f'        std::string_view path(&bytes[0], {len(data)});')
        else:
            body.append('        std::string_view path;')
        body.append(f'        if ({"!" if good else ""}local::valid_native_utf8_path(path)) {{ return {number+1}; }}')
        body.append('    }')
    body.append('    return 0;\n}')
    return preamble + '\n'.join(body)
cases=[
    ('inferred_utf8_path','static',preamble+'export fn validate(std::string_view path) -> bool { return local::valid_native_utf8_path(path); }',None),
    ('native_utf8_path','executable',native_program(),None),
    ('oversized_view','executable',preamble+'''fn main(i32 argc, char** argv) -> i32 {
        std::string_view path("abc", 5);
        if (local::valid_native_utf8_path(path)) { return 1; }
        return 0;
    }''',('bounds','outside the proven region','available')),
]
for name,target,body,diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix='linux-utf8-proof-' + name) as work:
        p=pathlib.Path(work)
        (p/'cinnabar.yaml').write_text(manifest.replace('TYPE',target))
        (p/'main.cb').write_text(body)
        result=subprocess.run([str(compiler),'--batch','build',str(p/'cinnabar.yaml'),'app'],
            text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        binaries=list((p/'.build/checked').rglob('app.exe' if sys.platform=='win32' else 'app'))
        if diagnostics:
            assert result.returncode!=0 and 'CAT1010' in result.stdout, (name,result.stdout)
            assert any(diag in result.stdout for diag in diagnostics), (name,result.stdout)
            assert not binaries, (name,binaries)
        else:
            assert result.returncode==0, (name,result.stdout)
            if target=='executable':
                assert len(binaries)==1, (name,result.stdout)
                native=subprocess.run([str(binaries[0])],timeout=10)
                assert native.returncode==0, (name,native.returncode,sample[native.returncode-1] if native.returncode in range(1,len(sample)+1) else None)
        print(name,'PASS',flush=True)
