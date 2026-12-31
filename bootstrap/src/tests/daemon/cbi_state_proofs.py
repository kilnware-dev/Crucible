"""Value-only inferred CBI state transitions across real static archives."""
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile

compiler=pathlib.Path(sys.argv[1]).resolve()
producer_manifest='''version: "2026.12"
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
'''
consumer_manifest='''version: "2026.12"
defaults:
  profile: proof
profiles:
  proof:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - LIBRARY
'''
api='''export fn choose(bool flag) -> i32 { if (flag) { return 7; } return 9; }
export fn identity(i32 value) -> i32 { return value; }
export fn always() -> i32 { return 4; }
'''
consumer='''include <base>;
import <base>;
fn main(i32 argc, char** argv) -> i32 {
    u08[10] backing;
    backing[7] = 7;
    backing[9] = 7;
    usize index = (usize)choose(argc == 1);
    return (i32)backing[index] - 7;
}
'''
identity='''include <base>;
import <base>;
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 0 || argc > 1) { return 0; }
    u08[2] backing;
    backing[0] = 7; backing[1] = 7;
    usize index = (usize)identity(argc);
    return (i32)backing[index] - 7;
}
'''

def build(p,target):
    return subprocess.run([str(compiler),'--batch','build',str(p/'cinnabar.yaml'),target],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)

def producer(p,code,proof=True):
    p.mkdir()
    (p/'base.cb').write_text('module base { include "base_api.cb"; import "base_api.cb"; }')
    (p/'base_api.cb').write_text(code)
    (p/'cinnabar.yaml').write_text(producer_manifest if proof else producer_manifest.replace('proofs: true','proofs: false'))
    result=build(p,'base'); assert result.returncode==0,result.stdout
    return p/'.build/proof'

def app(p,lib,code=consumer,proof=True,diagnostic=None):
    p.mkdir()
    (p/'main.cb').write_text(code)
    manifest=consumer_manifest.replace('LIBRARY',json.dumps(lib.as_posix()))
    (p/'cinnabar.yaml').write_text(manifest if proof else manifest.replace('proofs: true','proofs: false'))
    result=build(p,'app'); artifact=p/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
    if diagnostic:
        assert result.returncode!=0 and diagnostic in result.stdout,(p.name,result.stdout)
        assert not artifact.exists(),p.name
    else:
        assert result.returncode==0,(p.name,result.stdout)
        for args in ([],['argument']): assert subprocess.run([str(artifact),*args],timeout=10).returncode==0,p.name
    print(p.name,'PASS',flush=True)
    return artifact

with tempfile.TemporaryDirectory(prefix='cbi-state-proofs-') as tmp:
    root=pathlib.Path(tmp)
    valid=producer(root/'valid',api)
    descriptor=valid/'base.cbi'
    data=descriptor.read_text()
    assert 'STATE-SCALAR-1 3' in data,data
    p=root/'imported_bounds'
    artifact=app(p,valid)
    before=hashlib.sha256(artifact.read_bytes()).digest()
    manifest=p/'cinnabar.yaml';manifest.write_text(manifest.read_text().replace('proofs: true','proofs: false'))
    normal=build(p,'app'); assert normal.returncode==0,normal.stdout
    assert before==hashlib.sha256(artifact.read_bytes()).digest(),'proof profile changed native output'
    print('native_identity PASS',flush=True)
    app(root/'imported_parameter_identity',valid,identity)
    invalid=producer(root/'invalid',api.replace('return 7;','return 10;'))
    app(root/'imported_bad_index',invalid,diagnostic='CAT1010')
    unproved=producer(root/'unproved',api,False)
    assert 'STATE-SCALAR-1' not in (unproved/'base.cbi').read_text()
    app(root/'unproved_archive',unproved,diagnostic='CAT1010')
    rich=producer(root/'rich','#["example.metadata": {"nested": {"count": 7}, "name": "value"}]\n'+api)
    assert 'STATE-SCALAR-1 3' in (rich/'base.cbi').read_text()
    app(root/'source_backed_interface',rich)
    malformed=root/'malformed';shutil.copytree(valid,malformed)
    lines=data.splitlines();choose=next(i for i,line in enumerate(lines) if line.startswith('"base::choose(') and line.endswith(' 2'))
    lines[choose]=lines[choose][:-1]+'1';del lines[choose+1]
    (malformed/'base.cbi').write_text('\n'.join(lines)+'\n')
    app(root/'incomplete_domain',malformed,diagnostic='scalar contract does not cover the complete parameter domain')
    wrong_type=root/'wrong_type';shutil.copytree(valid,wrong_type)
    lines=data.splitlines();always=next(i for i,line in enumerate(lines) if line.startswith('"base::always('))
    chooser=next(line for line in lines if line.startswith('"base::choose(') and line.endswith(' 2')).split()
    bool_code=chooser[-2]
    parts=lines[always].split();parts[1]=bool_code;lines[always]=' '.join(parts)
    lines[always+1]='1 1 0'
    (wrong_type/'base.cbi').write_text('\n'.join(lines)+'\n')
    app(root/'wrong_scalar_signature',wrong_type,diagnostic='scalar contract signature does not match native declaration')
    mismatch=root/'mismatch';shutil.copytree(valid,mismatch)
    archives=[p for p in invalid.iterdir() if p.suffix in ('.a','.lib')]
    assert len(archives)==1,archives
    shutil.copyfile(archives[0],mismatch/archives[0].name)
    app(root/'mismatched_artifact',mismatch,diagnostic='native library does not match its Cinnabar interface')

# A concrete source-template instance has no independently callable native ABI
# in the archive. Its receiver lifetime is established at its actual callers.
# Consumer source is replayed, so genuine bad caller paths remain checked.
template_owner_api="namespace clib {\n  abstract #memory heap;\n\n  extern \"C\" abstract fn malloc(usize size) -> mut void* {\n    mut void* storage = malloc(size);\n    if (storage == nullptr) { return storage; }\n    if (size >= 16) {\n      heap += { storage, size, 16 };\n    } else if (size >= 8) {\n      heap += { storage, size, 8 };\n    } else if (size >= 4) {\n      heap += { storage, size, 4 };\n    } else if (size >= 2) {\n      heap += { storage, size, 2 };\n    } else {\n      heap += { storage, size };\n    }\n    return storage;\n  }\n\n  extern \"C\" abstract fn free(mut void* storage) {\n    free(storage);\n    if (storage == nullptr) { return; }\n    heap -= storage;\n  }\n}\n\n\nexport template<typename element_t>\nclass owner {\n  public:\n    fn owner() {}\n    fn ~owner() {\n      if (this.data != nullptr) {\n        discard $*this.data;\n        clib::free((mut void*)this.data);\n      }\n    }\n    fn acquire(mut this) -> bool {\n      mut element_t* storage = (mut element_t*)clib::malloc(#sizeof(element_t));\n      if (storage == nullptr) { return false; }\n      new element_t() @ (storage);\n      this.data = storage;\n      return true;\n    }\n    mut element_t* data;\n};\nfn concrete_library_root() -> i32 {\n  owner<i32> item;\n  if (!@item.acquire()) { return 0; }\n  *item.data = 7;\n  return *item.data - 7;\n}\n"
template_owner_consumer="include <base>;\nimport <base>;\nfn main(i32 argc, char** argv) -> i32 {\n  owner<i32> item;\n  if (!@item.acquire()) { return 0; }\n  *item.data = 9;\n  return *item.data - 9;\n}\n"
with tempfile.TemporaryDirectory(prefix='cbi-template-context-') as tmp:
    root=pathlib.Path(tmp)
    owner=producer(root/'owner',template_owner_api)
    app(root/'consumer',owner,template_owner_consumer)
    app(root/'consumer_dangling',owner,template_owner_consumer.replace(
        '  return *item.data - 9;', '  i32* stale = item.data;\n  discard $item;\n  return *stale - 9;'),diagnostic='CAT1010')
    bad=root/'bad_producer';bad.mkdir()
    (bad/'base.cb').write_text('module base { include "base_api.cb"; import "base_api.cb"; }')
    (bad/'base_api.cb').write_text(template_owner_api.replace('  return *item.data - 7;',
        '  i32* stale = item.data;\n  discard $item;\n  return *stale - 7;'))
    (bad/'cinnabar.yaml').write_text(producer_manifest)
    rejected=build(bad,'base')
    assert rejected.returncode!=0 and 'CAT1010' in rejected.stdout,rejected.stdout
    assert not (bad/'.build/proof/base.cbi').exists(),rejected.stdout
    print('template_context_invalid_real_library_root PASS',flush=True)

    # A finite compiler-fence requirement belongs to the source caller, not
    # to an arbitrary u08 sampled while publishing an ordinary native entry.
    fence_api = '''extern "intrinsic" fn atomic_fence(u08 ordering);
export fn fence(u08 ordering) { atomic_fence(ordering); }
'''
    fence_lib=producer(root/'fence',fence_api)
    fence_consumer='''include <base>;
import <base>;
fn main(i32 argc, char** argv) -> i32 { fence(4); return 0; }
'''
    app(root/'fence_valid',fence_lib,fence_consumer)
    app(root/'fence_invalid',fence_lib,fence_consumer.replace('fence(4)', 'fence(0)'),
        diagnostic='proved valid memory order')
    app(root/'fence_unknown',fence_lib,fence_consumer.replace('fence(4)', 'fence((u08)argc)'),
        diagnostic='proved valid memory order')
