"""Checked byte wrapper contracts survive a real static library interface."""
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[4]
provider = repo / 'libs/clib/main.cb'
api = repo / 'libs/std/bytes.cb'
manifest = '''version: "2026.12"
defaults:
  profile: proof
profiles:
  proof:
    optimization: O0
    proofs: true
targets:
'''
clib = '  clib:\n    type: interface\n    entry: '+json.dumps(provider.as_posix())+'\n'

def build(path, target):
    return subprocess.run([str(compiler),'--batch','build',str(path/'cinnabar.yaml'),target],
                          text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)

body = '''include <base>; import <base>;
include <clib>; import <clib>;
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 1 || argc > 16) { return 0; }
    usize count = (usize)argc;
    mut u08* first = (mut u08*)clib::malloc(count);
    if (first == nullptr) { return 0; }
    for (usize index = 0; index < count; ++index) { new u08(void) @ (first + index); }
    mut u08* second = (mut u08*)clib::malloc(count);
    if (second == nullptr) {
        for (usize index = 0; index < count; ++index) { discard $first[index]; }
        clib::free(first);
        return 0;
    }
    for (usize index = 0; index < count; ++index) { new u08(void) @ (second + index); }
    std::bytes::fill(first, 7, count);
    std::bytes::copy(second, first, count);
    bool equal = std::bytes::equal(first, second, count);
    u08 observed = second[0];
    for (usize index = 0; index < count; ++index) { discard $first[index]; }
    for (usize index = 0; index < count; ++index) { discard $second[index]; }
    clib::free(first); clib::free(second);
    if (!equal) { return 2; }
    return (i32)observed - 7;
}
'''
cases = {
    'runtime_count': (body, None),
    'zero_null': (body.replace('std::bytes::fill(first, 7, count);',
        'std::bytes::zero(nullptr, 0); std::bytes::fill(first, 7, count);'), None),
    'uninitialized_source': (body.replace('std::bytes::fill(first, 7, count);',''), 'initialized'),
    'too_large': (body.replace('std::bytes::copy(second, first, count);',
        'std::bytes::copy(second, first, count + 16);'), ('fits within this storage range', 'copy range is not proven live, in bounds and accessible')),
    'overlap': (body.replace('std::bytes::copy(second, first, count);',
        'std::bytes::copy(first, first, count);'), 'overlap'),
    'move_overlap': (body.replace('std::bytes::copy(second, first, count);',
        'std::bytes::move(first, first, count); std::bytes::copy(second, first, count);'), None),
}
with tempfile.TemporaryDirectory(prefix='cbi-byte-proofs-') as tmp:
    root = pathlib.Path(tmp)
    producer = root/'producer'; producer.mkdir()
    (producer/'base.cb').write_text('include <clib>; module base { include "api.cb"; import "api.cb"; }')
    (producer/'api.cb').write_text(api.read_text())
    (producer/'cinnabar.yaml').write_text(manifest+'  base:\n    type: static\n    entry: base.cb\n'+clib)
    result=build(producer,'base')
    assert result.returncode==0,result.stdout
    library=producer/'.build/proof'
    assert 'STATE-BYTE-1 6' in (library/'base.cbi').read_text()
    for name,(source,diagnostic) in cases.items():
        path=root/name;path.mkdir()
        (path/'main.cb').write_text(source)
        (path/'cinnabar.yaml').write_text(manifest+'  app:\n    type: executable\n    entry: main.cb\n    library-paths:\n      - '+json.dumps(library.as_posix())+'\n'+clib)
        result=build(path,'app')
        binary=path/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
        if diagnostic:
            assert result.returncode!=0 and any(message in result.stdout for message in (diagnostic if isinstance(diagnostic, tuple) else (diagnostic,))),(name,result.stdout)
            assert not binary.exists()
        else:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(binary),'one','two'],timeout=10).returncode==0,name
        print(name,'PASS',flush=True)
        if name == 'runtime_count':
            before=hashlib.sha256(binary.read_bytes()).digest()
            config=path/'cinnabar.yaml'
            config.write_text(config.read_text().replace('proofs: true','proofs: false'))
            normal=build(path,'app')
            assert normal.returncode==0,normal.stdout
            assert hashlib.sha256(binary.read_bytes()).digest()==before,'proofs changed the native executable'
            print('native_identity PASS',flush=True)

    # A missing or malformed summary cannot bless a linked native call.
    bad=root/'bad_interface';shutil.copytree(library,bad)
    cbi=bad/'base.cbi';data=cbi.read_text()
    lines=data.splitlines();start=next(i for i,line in enumerate(lines) if line.startswith('STATE-BYTE-1 '))
    parts=lines[start+1].split()
    parts[-8]='999999' # invalid second parameter index or fill sentinel
    lines[start+1]=' '.join(parts)
    cbi.write_text('\n'.join(lines)+'\n')
    path=root/'malformed';path.mkdir()
    (path/'main.cb').write_text(body)
    (path/'cinnabar.yaml').write_text(manifest+'  app:\n    type: executable\n    entry: main.cb\n    library-paths:\n      - '+json.dumps(bad.as_posix())+'\n'+clib)
    result=build(path,'app')
    assert result.returncode!=0 and 'byte contract' in result.stdout,result.stdout
    print('malformed_byte_contract PASS',flush=True)


    missing=root/'missing_interface';shutil.copytree(library,missing)
    (missing/'base.cbi').write_text('\n'.join(data.splitlines()[:start])+'\n')
    path=root/'missing';path.mkdir()
    (path/'main.cb').write_text(body)
    (path/'cinnabar.yaml').write_text(manifest+'  app:\n    type: executable\n    entry: main.cb\n    library-paths:\n      - '+json.dumps(missing.as_posix())+'\n'+clib)
    result=build(path,'app')
    assert result.returncode!=0 and 'no trusted state-transition contract' in result.stdout,result.stdout
    print('missing_byte_contract PASS',flush=True)
