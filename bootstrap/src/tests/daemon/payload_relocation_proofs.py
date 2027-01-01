"""Relocation transfers dispatch-owned values and invalidates their old aliases."""
import hashlib
import json
import pathlib
import subprocess
import sys
import tempfile

def artifact_digest(binary):
    content=bytearray(binary.read_bytes())
    if sys.platform=='win32':
        # The Windows linker emits the wall-clock COFF TimeDateStamp.
        # Ignore only those four validated PE header bytes; every section,
        # data directory, relocation and other header byte remains exact.
        assert len(content)>=64 and content[:2]==b'MZ', 'invalid native PE artifact'
        pe=int.from_bytes(content[60:64],'little')
        assert 64<=pe<=len(content)-24 and content[pe:pe+4]==b'PE\0\0', 'invalid native PE header'
        content[pe+8:pe+12]=bytes(4)
    return hashlib.sha256(content).digest()

compiler=pathlib.Path(sys.argv[1]).resolve()
providers=pathlib.Path(__file__).resolve().parents[4]/'libs'
manifest='''version: "2026.12"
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
''' + 'providers:\n  - type: directory\n    path: ' + json.dumps(providers.as_posix()) + '\n'
header='''class failure {
  public:
    fn failure(i32 code) : this.code = code {}
    i32 code;
};
'''
ordinary=header+'''fn choose() -> i32 | failure { return failure(7); }
fn forward() ! failure {
    choose() ?? {
        case i32 value: return;
        case failure problem: raise $problem;
    };
}
fn main(i32 argc, char** argv) -> i32 {
    forward() ?? { case failure problem: return problem.code - 7; };
    return 1;
}
'''
raised=header+'''fn first() ! failure { raise failure(7); }
fn forward() ! failure {
    first() ?? { case failure problem: raise $problem; };
}
fn main(i32 argc, char** argv) -> i32 {
    forward() ?? { case failure problem: return problem.code - 7; };
    return 1;
}
'''
scalar='''fn choose() -> i32 | bool { return 7; }
fn main(i32 argc, char** argv) -> i32 {
    choose() ?? {
        case i32 value:
            i32 moved = $value;
            return moved - 7;
        case bool: return 1;
    };
    return 1;
}
'''
stale=scalar.replace('i32 moved = $value;', 'i32* alias = &value; i32 moved = $value;').replace('return moved - 7;', 'return *alias - moved;')
destroyed='''class failure {
    i32 code;
    mut i32* marker;
    fn failure(i32 value, mut i32* destination) { this.code = value; this.marker = destination; }
    fn ~failure() { *this.marker = this.code; }
}

fn choose(mut i32* marker) -> void | failure { return failure(7, marker); }

fn main(i32 argc, char** argv) -> i32 {
    i32 marker = 0;
    i32 code = choose(&marker) ?? {
        case void: yield 99;
        case failure value: yield value.code;
    };
    if (code != 7) { return 1; }
    return marker - 7;
}
'''
default_destroyed=destroyed.replace('case failure value: yield value.code;', 'default: yield 7;')
expired_field='''class failure {
    i32 code;
    fn failure(i32 value) { this.code = value; }
}
fn choose() -> void | failure { return failure(7); }
fn main(i32 argc, char** argv) -> i32 {
    i32* saved = nullptr;
    {
        var choice = choose();
        choice ?? {
            case void: yield;
            case failure value: saved = &value.code; yield;
        };
    }
    return *saved;
}
'''
nested_owner='''include <clib>;
import <clib>;
class stateless_policy {}
class policy {
    i32 code;
    stateless_policy empty;
    fn policy() : this.code = 7 {}
}
class owner {
    mut i32* ptr;
    mut i32* marker;
    policy metadata;
    fn owner(mut i32* ptr, mut i32* marker) : this.ptr = ptr, this.marker = marker {}
    fn ~owner() {
        discard $*this.ptr;
        clib::free(this.ptr);
        *this.marker = *this.marker + 1;
    }
}
fn choose(mut i32* ptr, mut i32* marker, bool active) -> owner | bool {
    if (active) { return owner(ptr,marker); }
    return false;
}
fn main(i32 argc, char** argv) -> i32 {
    mut i32* p = (mut i32*)clib::malloc(4);
    if (p == nullptr) { return 0; }
    new i32(7) @ (p);
    i32 marker = 0;
    {
        owner moved = choose(p,&marker,argc==1) ?? {
            case owner value: yield $value;
            case bool: discard $*p; clib::free(p); return 0;
        };
        if (marker != 0 || *moved.ptr != 7 || moved.metadata.code != 7) { return 1; }
    }
    return marker - 1;
}
'''
stale_nested=nested_owner.replace('case owner value: yield $value;',
    'case owner value: i32* stale=&value.metadata.code; owner forwarded=$value; discard *stale; yield $forwarded;')
custom_nested=nested_owner.replace('    stateless_policy empty;', '''    stateless_policy empty;
    fn policy(policy$ source) { this.code = source.code + 1; abandon $source; }''')

stale_same_address='''include <clib>;
import <clib>;
class stateless_policy {}
class item {
    i32* pointer;
    stateless_policy policy;
    fn item(i32* p) : this.pointer = p {}
}
fn choose(i32* pointer) -> item | bool { return item(pointer); }
fn main(i32 argc, char** argv) -> i32 {
    mut i32* backing=(mut i32*)clib::malloc(4);
    if (backing==nullptr) { return 0; }
    new i32(7) @ (backing);
    i32* stale=&*backing;
    discard $*backing;
    new i32(9) @ (backing);
    item moved=choose(stale) ?? {
        case item value: yield $value;
        case bool: discard $*backing; clib::free(backing); return 0;
    };
    discard *moved.pointer;
    discard $*backing;
    clib::free(backing);
    return 0;
}
'''

cases=[('active_class_payload_cleanup',destroyed,None),('default_active_class_payload_cleanup',default_destroyed,None),
       ('expired_class_payload_field',expired_field,'invalidated lifetime'),('ordinary_record_payload',ordinary,None),('raised_owned_payload',raised,None),
       ('ordinary_scalar_payload',scalar,None),('stale_payload_alias',stale,'invalidated lifetime'),
       ('nested_generated_owned_payload',nested_owner,None),('stale_nested_payload_alias',stale_nested,'invalidated lifetime'),
       ('nested_custom_move_not_generated',custom_nested,'CAT1010'),
       ('nested_move_does_not_revive_same_address',stale_same_address,'invalidated lifetime')]
for name,source,diagnostic in cases:
    with tempfile.TemporaryDirectory(prefix='payload-relocation-'+name) as tmp:
        path=pathlib.Path(tmp);config=path/'cinnabar.yaml'
        config.write_text(manifest);(path/'main.cb').write_text(source)
        command=[str(compiler),'--batch','build',str(config),'app']
        result=subprocess.run(command,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        binary=path/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
        if diagnostic:
            assert result.returncode!=0 and 'CAT1010' in result.stdout and diagnostic in result.stdout,(name,result.stdout)
            assert not binary.exists()
        else:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(binary)],timeout=10).returncode==0
            before=artifact_digest(binary)
            config.write_text(manifest.replace('proofs: true','proofs: false'))
            result=subprocess.run(command,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
            assert result.returncode==0,(name,result.stdout)
            assert artifact_digest(binary)==before,'proof metadata changed native output'
        print(name,'PASS',flush=True)
