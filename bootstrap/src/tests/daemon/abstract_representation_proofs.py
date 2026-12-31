"""Focused source-backed C-library representation and termination contracts."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
repo=Path(__file__).resolve().parents[4]
source='namespace runtime { abstract #memory heap; }\n'+(repo/'libs/clib/common.cb').read_text().split('export namespace clib {',1)[1].rsplit('}',1)[0]
manifest='''version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
def entry(body): return 'fn main(i32 argc, char** argv) -> i32 { '+body+' }\n'
fill='u08[3] first; memset((mut void*)&first[0],263,3); '
copy=fill+'u08[3] second; memcpy((mut void*)&second[0],(void*)&first[0],3); '
checks={
    'copy_and_fill': (source,copy+'return (i32)second[2]-7;',True),
    'copy_return_alias': (source,fill+'u08[3] second; mut u08* result=(mut u08*)memcpy((mut void*)&second[0],(void*)&first[0],3); return (i32)result[2]-7;',True),
    'fill_oob': (source,'u08[2] first; memset((mut void*)&first[0],7,3); return 0;',False),
    'copy_overlap': (source,fill+'memcpy((mut void*)&first[1],(void*)&first[0],2); return 0;',False),
    'move_overlap': (source,fill+'memmove((mut void*)&first[1],(void*)&first[0],2); return (i32)first[2]-7;',True),
    'compare_actual_result': (source,copy+'if (memcmp((void*)&first[0],(void*)&second[0],3)!=0) { mut u08* pointer=&first[0]; return (i32)pointer[99]; } return 0;',True),
    'copy_uninitialized': (source,'mut u08* first=(mut u08*)malloc(1); if(first==nullptr){return 0;} new u08(void) @ (first); u08[1] second; memcpy((mut void*)&second[0],(void*)first,1); discard $*first; free(first); return 0;' ,False),
    'copy_stale': (source,'mut u08* stale=nullptr; {u08 value=7; stale=&value;} u08[1] next; memcpy((mut void*)&next[0],(void*)stale,1); return 0;',False),
    'puts_literal': (source,'puts("native representation"); return 0;',True),
    'puts_unterminated': (source,'char text=(char)65; puts(&text); return 0;',False),
    'abort_unreachable': (source,'abort(); u08[1] bytes; mut u08* pointer=&bytes[0]; return (i32)pointer[7];',True),
    'exit_unreachable': (source,'exit(0); u08[1] bytes; mut u08* pointer=&bytes[0]; return (i32)pointer[7];',True),
    'forged_comparison': (source.replace('abstract_observe_compare(lhs, rhs, size, result);','abstract_observe_compare(lhs, rhs, size, 0);'),copy+'return memcmp((void*)&first[0],(void*)&second[0],3);',False),
    'forged_destination': (source.replace('abstract_observe_copy(destination, source, size, false, result);','abstract_observe_copy(nullptr, source, size, false, result);'),copy+'return 0;',False),
    'ordinary_intrinsic': (source,'abstract_observe_fill(nullptr, 0, 0, nullptr); return 0;',False),
    'composed_copy_effect': (source.replace('    extern "C" abstract fn memcpy', '    abstract fn copied(mut void* destination, void* source, usize size, mut void* actual) { abstract_observe_copy(destination, source, size, false, actual); }\n    extern "C" abstract fn memcpy').replace('abstract_observe_copy(destination, source, size, false, result);','copied(destination, source, size, result);'),copy+'return (i32)second[2]-7;',True),
}
with tempfile.TemporaryDirectory(prefix='abstract-representation-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    for key,(model,body,ok) in checks.items():
        (path/'main.cb').write_text(model+entry(body))
        checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
        assert (checked.returncode==0)==ok,(key,checked.stdout+checked.stderr)
        print(key,'PASS',flush=True)
    if sys.platform.startswith('linux'):
        (path/'main.cb').write_text(source+entry(copy+'if (memcmp((void*)&first[0],(void*)&second[0],3)!=0) { return 1; } puts("native representation"); return (i32)second[2]-7;'))
        built=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
        assert built.returncode==0,built.stdout+built.stderr
        executed=subprocess.run([path/'.build/checked/app'],capture_output=True,timeout=10)
        assert executed.returncode==0 and executed.stdout==b'native representation\n',executed
        print('native representation PASS',flush=True)
