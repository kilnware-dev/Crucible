"""Ordered state transitions for scalar-field records in standalone static CBI."""
import hashlib
import json
import pathlib
import shlex
import shutil
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
producer_manifest = """version: "2026.12"
defaults:
  profile: proof
profiles:
  proof:
    optimization: O0
    proofs: true
targets:
  base:
    type: static
    entry: base.cb
"""
consumer_manifest = producer_manifest.replace("base:\n", "app:\n").replace("type: static", "type: executable").replace("entry: base.cb", "entry: main.cb\n    library-paths:\n      - LIBRARY")
api = """export class pair {
  public:
    fn get(this) -> i32 {
        meta if (concept { typename Feature; }) { return 99; }
        else { return this.value; }
    }
    fn set(mut this, i32 value) { this.value = value; }
    fn hidden(this) -> i32 { return this.get(); }
    i32 value;
};
export fn read(pair value) -> i32 { return value.value; }
export fn force_methods() -> i32 {
    pair first;
    @first.set(7);
    return first.get() + read(first) + first.hidden();
}
export fn set_and_read(mut pair& a, pair& b) -> i32 {
    a.value = 7;
    return b.value;
}
"""
header = 'include <base>;\nimport <base>;\n'
positive = header + """fn main(i32 argc, char** argv) -> i32 {
    pair first;
    i32& reference = first.value;
    @first.set(7);
    u08[8] backing;
    backing[7] = 7;
    usize index = (usize)set_and_read(@first, first);
    return first.get() + reference + read(first) + (i32)backing[index] - 28;
}
"""
expired = header + """fn main(i32 argc, char** argv) -> i32 {
    pair* pointer;
    { pair first; pointer = &first; }
    return pointer->get();
}
"""

def build(path, target):
    return subprocess.run([str(compiler), '--batch', 'build', str(path / 'cinnabar.yaml'), target],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=60)

def producer(path, source=api):
    path.mkdir()
    (path / 'api.cb').write_text(source)
    (path / 'base.cb').write_text('module base { include "api.cb"; import "api.cb"; }')
    (path / 'cinnabar.yaml').write_text(producer_manifest)
    result=build(path,'base'); assert result.returncode==0, result.stdout
    return path / '.build/proof'

def app(path, library, code=positive, diagnostic=None, feature=False):
    path.mkdir()
    (path / 'main.cb').write_text(code)
    manifest=consumer_manifest.replace('LIBRARY',json.dumps(library.as_posix()))
    if feature: manifest+='platforms:\n  host:\n    triple: host\n    types:\n      - Feature\n'
    (path / 'cinnabar.yaml').write_text(manifest)
    result = build(path, 'app')
    artifact = path / '.build/proof' / ('app.exe' if sys.platform == 'win32' else 'app')
    if diagnostic:
        assert result.returncode!=0 and diagnostic in result.stdout, (path.name,result.stdout)
        assert not artifact.exists(), path.name
    else:
        assert result.returncode==0, (path.name,result.stdout)
        assert subprocess.run([str(artifact)], timeout=10).returncode==0, path.name
    print(path.name,'PASS',flush=True)
    return artifact

with tempfile.TemporaryDirectory(prefix='cbi-record-proofs-') as tmp:
    root = pathlib.Path(tmp)
    lib = producer(root/'producer')
    descriptor = lib/'base.cbi'
    original=descriptor.read_text()
    lines=original.splitlines()
    extension=next(i for i,line in enumerate(lines) if line.startswith('STATE-RECORD-1 '))
    entries=[shlex.split(line) for line in lines[extension+1:]]
    assert len(entries)==4 and all(len(entry)==2 for entry in entries),entries
    assert any('pair::get(' in symbol for symbol,_ in entries)
    assert any('pair::set(' in symbol for symbol,_ in entries)
    assert any('::read(' in symbol for symbol,_ in entries)
    assert any('::set_and_read(' in symbol for symbol,_ in entries)
    assert not any('::hidden(' in symbol for symbol,_ in entries)
    path=root/'record_alias_and_value'
    artifact=app(path,lib)
    before=hashlib.sha256(artifact.read_bytes()).digest()
    manifest=path/'cinnabar.yaml';manifest.write_text(manifest.read_text().replace('proofs: true','proofs: false'))
    result=build(path,'app'); assert result.returncode==0,result.stdout
    assert before==hashlib.sha256(artifact.read_bytes()).digest(),'proof changed native output'
    print('native_identity PASS',flush=True)
    app(root/'expired_receiver',lib,expired,'invalidated lifetime')
    app(root/'expired_member',lib,header+'''fn main(i32 argc, char** argv) -> i32 {
        pair first;
        discard $first.value;
        return first.get();
    }''','invalidated lifetime')
    app(root/'different_alias',lib,header+'''fn main(i32 argc, char** argv) -> i32 {
        pair first;
        pair second;
        second.value = 8;
        u08[8] backing;
        backing[7] = 7;
        usize index = (usize)set_and_read(@first, second);
        return (i32)backing[index] - 7;
    }''','CAT1010')
    app(root/'unmodeled_callee',lib,header+'''fn main(i32 argc, char** argv) -> i32 {
        pair first;
        return first.hidden();
    }''','CAT1010')
    app(root/'different_consumer_configuration',lib,positive.replace('    pair first;',
        '    meta if (concept { typename Feature; }) {} else { return 1; }\n    pair first;'),feature=True)
    layout=root/'source_layout';shutil.copytree(lib,layout)
    # A CBI which declares a different layout from the producer's resolved
    # native layout cannot establish the imported state transition.
    (layout/'base.cbi').write_text(original.replace('    i32 value;','    i32 prefix;\n    i32 value;',1))
    app(root/'source_layout_mismatch',layout,diagnostic='record contract does not match')
    missing=root/'missing';shutil.copytree(lib,missing)
    (missing/'base.cbi').write_text('\n'.join(lines[:extension])+'\n')
    app(root/'missing_contract',missing,diagnostic='CAT1010')
    malformed=root/'malformed';shutil.copytree(lib,malformed)
    changed=lines[:]
    for i,(symbol,raw) in enumerate(entries,extension+1):
        if 'pair::get(' not in symbol: continue
        value=json.loads(raw);value['parameters'][0]['fields'][0][2]+=1
        raw=json.dumps(value,separators=(',',':'),sort_keys=True)
        changed[i]=json.dumps(symbol)+' '+json.dumps(raw)
    (malformed/'base.cbi').write_text('\n'.join(changed)+'\n')
    app(root/'mismatched_layout',malformed,diagnostic='record contract does not match')
    # A syntactically valid but wrong signature is rejected at the call.
    wrong=root/'signature';shutil.copytree(lib,wrong)
    changed=lines[:]
    for i,(symbol,raw) in enumerate(entries,extension+1):
        if 'pair::get(' not in symbol: continue
        value=json.loads(raw);value['parameters'][0]['pointer']=0
        changed[i]=json.dumps(symbol)+' '+json.dumps(json.dumps(value,separators=(',',':'),sort_keys=True))
    (wrong/'base.cbi').write_text('\n'.join(changed)+'\n')
    app(root/'signature_mismatch',wrong,diagnostic='record contract does not match')
    # A fabricated proof transition cannot read an uninitialized local
    # scalar just because the record parameter's type is correct. The
    # replay uses the ordinary state load, not a trusted result range.
    uninit=root/'uninit';shutil.copytree(lib,uninit)
    changed=lines[:]
    for i,(symbol,raw) in enumerate(entries,extension+1):
        if 'pair::set(' not in symbol: continue
        value=json.loads(raw)
        local=next(op['register'] for op in value['operations'] if op['kind']=='allocate')
        value['operations']=[op for op in value['operations'] if not (op['kind']=='store' and op['operands'][0]==local)]
        changed[i]=json.dumps(symbol)+' '+json.dumps(json.dumps(value,separators=(',',':'),sort_keys=True))
    (uninit/'base.cbi').write_text('\n'.join(changed)+'\n')
    app(root/'uninitialized_replay',uninit,diagnostic='initialized')
