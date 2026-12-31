"""Actual Win32 borrowed/pseudo handle and output-owned handle contracts; compile-only witnesses."""
from pathlib import Path
import subprocess, sys, tempfile
compiler=Path(sys.argv[1]).resolve(); repo=Path(__file__).resolve().parents[4]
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
source=(repo/'libs/std/platform/win32/process.cb').read_text()
bindings=source[source.index('namespace win32 {'):source.index('\nnamespace std {')]
base='''include "types.cb"; import "types.cb";
include "concurrency.cb"; import "concurrency.cb";
#["state": {"operation": "terminate"}] extern "C" fn abort();
'''+bindings+'''
extern "intrinsic" {
    template<typename T> fn abstract_require_owned_handle_output(mut T* output);
    template<typename T> fn abstract_observe_owned_handle_output(mut T* output, bool success);
}
extern "C" abstract fn native_process(mut win32::process_information* output) -> i32 {
    abstract_require_owned_handle_output<win32::process_information>(output);
    i32 status=native_process(output);
    if (status != 0) {
        abstract_observe_owned_handle_output<win32::process_information>(output,false);
        return status;
    }
    abstract_observe_owned_handle_output<win32::process_information>(output,true);
    return status;
}
'''
entry='''fn main(i32 argc, char** argv) -> i32 { BODY return 0; }\n'''
borrowed='''win32::HANDLE source=win32::GetStdHandle(0xfffffff5);
 if (source == nullptr || (usize)source == (usize)(ptrdiff)-1) { return 0; }
 win32::HANDLE process=win32::GetCurrentProcess();
 win32::HANDLE duplicate;
 if (win32::DuplicateHandle(process,source,process,&duplicate,0,win32::BOOL::TRUE,2)==win32::BOOL::FALSE) { return 0; }
 if (win32::CloseHandle(duplicate)==win32::BOOL::FALSE) { abort(); }'''
record='''win32::process_information info;
 if (native_process(&info) != 0) { return 0; }
 discard info.process_id;
 u32 status=0;
 if (win32::GetExitCodeProcess(info.process,&status)!=win32::BOOL::FALSE) { discard status; }
 if (win32::CloseHandle(info.process)==win32::BOOL::FALSE) { abort(); }
 if (win32::CloseHandle(info.thread)==win32::BOOL::FALSE) { abort(); }'''
cases={
 'actual_duplicate_borrowed':(borrowed,None),
 'actual_pseudo_representation':('win32::HANDLE process=win32::GetCurrentProcess(); if ((usize)process!=(usize)(ptrdiff)-1) { discard *((mut char*)process); }',None),
 'borrowed_handle_cannot_close':(borrowed[:borrowed.index(' win32::HANDLE process')]+ ' discard win32::CloseHandle(source);','release'),
 'handle_output_failure_unspecified':(borrowed.replace('==win32::BOOL::FALSE) { return 0; }','==win32::BOOL::FALSE) { discard duplicate; return 0; }',1),'initialized'),
 'handle_output_leak':(borrowed.replace(' if (win32::CloseHandle(duplicate)==win32::BOOL::FALSE) { abort(); }',''),'owned resource'),
 'handle_output_overwrite':(borrowed.replace(' if (win32::CloseHandle(duplicate)', ' discard win32::DuplicateHandle(process,source,process,&duplicate,0,win32::BOOL::TRUE,2);\n if (win32::CloseHandle(duplicate)'),'overwrite a live resource'),
 'handle_output_stale':(borrowed+' u32 code=0; discard win32::GetExitCodeProcess(duplicate,&code);','live owned'),
 'owned_record_outputs':(record,None),
 'owned_record_missing_close':(record.replace(' if (win32::CloseHandle(info.thread)==win32::BOOL::FALSE) { abort(); }',''),'owned resource'),
 'owned_record_failure_unspecified':(record.replace('if (native_process(&info) != 0) { return 0; }','if (native_process(&info) != 0) { discard info.thread; return 0; }'),'initialized'),
 'owned_record_handle_not_memory':(record.replace('discard info.process_id;','discard *((mut char*)info.process);'),'bytes are proven available'),
}
with tempfile.TemporaryDirectory(prefix='win32-native-handle-output-') as name:
 root=Path(name); (root/'cinnabar.yaml').write_text(manifest)
 for file in ('types.cb','concurrency.cb'):(root/file).write_bytes((repo/'libs/windows'/file).read_bytes())
 for key,(body,expected) in cases.items():
  (root/'main.cb').write_text(base+entry.replace('BODY',body))
  checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
  output=checked.stdout+checked.stderr
  assert (checked.returncode==0 if expected is None else checked.returncode!=0 and expected in output),(key,output)
  print(key,'PASS',flush=True)
