"""Exercise actual clib source-backed contracts, not only isolated declarations."""
from pathlib import Path
import platform
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
repo=Path(__file__).resolve().parents[4]
if not sys.platform.startswith('linux') or platform.machine().lower() not in ('x86_64','amd64'):
    print('Linux x86_64 native clib fixture skipped on other target')
    raise SystemExit(0)
manifest=f'''version: "2026.12"
defaults:
  profile: checked
  platform: native
platforms:
  native:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - "{(repo / 'libs').as_posix()}"
'''
base='include <clib>;\ninclude <linux>;\nimport <clib>;\nimport <linux>;\n'
def entry(body): return base+'fn main(i32 argc, char** argv) -> i32 { '+body+' }\n'
valid=entry('''usize count = clib::strlen("clib proof");
    if (count != 10) { return 1; }
    linux::timespec timestamp;
    if (linux::clock_gettime(linux::CLOCK_REALTIME, &timestamp) != 0) { return 2; }
    discard timestamp.tv_sec;
    if (linux::write(1, "clib proof", count) != 10) { return 3; }
    return 0;''')
errno_workflow=entry('''i64 result=linux::write(-1,"x",1);
    if (result >= 0) { return 1; }
    i32 code=*linux::__errno_location();
    if (code <= 0) { return 2; }
    return 0;''')
borrow='''extern "intrinsic" {
    template<typename value_t>
    fn abstract_observe_borrowed_value(mut value_t* pointer);
}
extern "C" abstract fn borrow_int(mut i32* source) -> mut i32* {
    mut i32* observed=borrow_int(source);
    abstract_observe_borrowed_value<i32>(observed);
    return observed;
}
'''
def borrowed_entry(body): return base+borrow+'fn main(i32 argc, char** argv) -> i32 { '+body+' }\n'
cases={
    'valid':(valid,None),
    'borrowed_alias_reads':(borrowed_entry('mut i32 source=7; mut i32* ptr=borrow_int(&source); i32* alias=ptr; discard *ptr; discard *alias; return 0;'),None),
    'borrowed_overlapping_original_read':(borrowed_entry('mut i32 source=7; mut i32* ptr=borrow_int(&source); if (ptr==&source) { discard *ptr; discard source; } else { discard *ptr; discard source; } return 0;'),None),
    'borrowed_known_alias_overwrite':(borrowed_entry('mut i32 source=7; mut i32* ptr=borrow_int(&source); if (ptr==&source) { source=9; discard *ptr; } return 0;'),'invalidated lifetime'),
    'borrowed_possible_alias_overwrite':(borrowed_entry('mut i32 source=7; mut i32* ptr=borrow_int(&source); source=9; discard *ptr; return 0;'),'invalidated lifetime'),
    'borrowed_unexposed_stack_write_preserved':(borrowed_entry('mut i32 source=7; i32 local=0; mut i32* ptr=borrow_int(&source); local=3; discard *ptr; return local-3;'),None),
    'borrowed_wrong_identity':(base+borrow.replace('abstract_observe_borrowed_value<i32>(observed);','abstract_observe_borrowed_value<i32>(source);')+'fn main(i32 argc, char** argv) -> i32 { i32 source=7; discard borrow_int(&source); return 0; }','observed native return address'),
    'borrowed_heap_alias_lifetime_end':(borrowed_entry('mut void* storage=clib::malloc(4); if (storage==nullptr) { return 0; } mut i32* source=(mut i32*)storage; new i32(7) @ (source); mut i32* ptr=borrow_int(source); discard $*source; clib::free(storage); discard *ptr; return 0;'),'invalidated lifetime'),
    'errno_workflow':(errno_workflow,None),
    'errno_stale':(entry('mut i32* pointer=linux::__errno_location(); discard clib::strlen("x"); discard *pointer; return 0;'),'invalidated lifetime'),
    'errno_write':(entry('mut i32* pointer=linux::__errno_location(); *pointer=0; return 0;'),'borrowed native value'),
    'errno_wrong_type':(entry('u64* pointer=(u64*)linux::__errno_location(); discard *pointer; return 0;'),'borrowed native value'),
    'strlen_nonterminated':(entry('char value=(char)65; discard clib::strlen(&value); return 0;'),'terminator'),
    'write_oob':(entry('discard linux::write(1,"abc",5); return 0;'),'storage range'),
    'clock_null':(entry('discard linux::clock_gettime(linux::CLOCK_REALTIME,nullptr); return 0;'),'null'),
    'clock_unspecified_failure':(entry('linux::timespec timestamp; discard linux::clock_gettime(linux::CLOCK_REALTIME,&timestamp); discard timestamp.tv_sec; return 0;'),'initialized'),
}
with tempfile.TemporaryDirectory(prefix='actual-clib-proof-') as name:
    root=Path(name); (root/'cinnabar.yaml').write_text(manifest)
    for key,(source,expected) in cases.items():
        (root/'main.cb').write_text(source)
        checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
        output=checked.stdout+checked.stderr
        assert (checked.returncode==0 if expected is None else checked.returncode!=0 and expected in output),(key,output)
        print(key,'PASS',flush=True)
    (root/'main.cb').write_text(valid)
    built=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
    assert built.returncode==0,built.stdout+built.stderr
    artifacts=list((root/'.build').rglob('app')); assert len(artifacts)==1,artifacts
    actual=subprocess.run([artifacts[0]],capture_output=True,timeout=10)
    assert actual.returncode==0 and actual.stdout==b'clib proof',actual
    print('actual clib native workflow PASS',flush=True)
    (root/'main.cb').write_text(errno_workflow)
    built=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
    assert built.returncode==0,built.stdout+built.stderr
    actual=subprocess.run([artifacts[0]],capture_output=True,timeout=10)
    assert actual.returncode==0 and not actual.stdout,actual
    print('actual clib native errno workflow PASS',flush=True)
