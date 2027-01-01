"""Actual Win32 console and queried synchronous standard-output contracts."""
from pathlib import Path
import subprocess, sys, tempfile
compiler=Path(sys.argv[1]).resolve(); repo=Path(__file__).resolve().parents[4]
platform='Windows'
triple='x86_64-pc-windows-msvc'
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
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - "{(repo/'libs').as_posix()}"
'''
source=(repo/'libs/std/platform/win32/io/file.cb').read_text()
# Include the actual shipped caller, with only its enclosing namespace
# changed to avoid colliding with the host platform's standard library.
constants='\n'.join(line for line in source.splitlines() if 'meta const u32 native_error_' in line)
start=source.index('    fn native_output_failure_kind(')
end=source.index('    export fn write_native_file(',start)
caller=source[source.index('    export fn write_native_console('):source.index('    export fn seek_native_file(')]
caller='namespace console_check {\n'+constants+'\n'+source[start:end].replace('export fn','fn')+caller.replace('export fn','fn')+'}\n'
native_bindings = 'include <windows>; import <windows>;\n'
base='''include <std>; import <std::memory>; import <std::limits>; import <std::io>;
'''+native_bindings+caller+'''
extern "intrinsic" { template<typename T> fn abstract_observe_output(mut T* output, bool initialized); }
extern "intrinsic" { fn abstract_require_scoped_synchronous_io(); }
extern "system" abstract fn unrelated_native(mut void* handle, mut u32* output) -> i32 {
    abstract_require_scoped_synchronous_io();
    return unrelated_native(handle,output);
}
extern "C" abstract fn bad_before_output(mut u32* output) -> i32 {
    discard *output;
    return bad_before_output(output);
}
extern "C" abstract fn bad_after_unobserved_output(mut u32* output) -> i32 {
    i32 status=bad_after_unobserved_output(output);
    discard *output;
    return status;
}
extern "C" abstract fn bad_after_unspecified_output(mut u32* output) -> i32 {
    i32 status=bad_after_unspecified_output(output);
    abstract_observe_output<u32>(output,false);
    discard *output;
    return status;
}
'''
entry='''fn main(i32 argc, char** argv) -> i32 { BODY return 0; }\n'''
borrow='''win32::HANDLE handle=win32::GetStdHandle(0xfffffff5);
 if (handle == (win32::HANDLE)(ptrdiff)-1) { return 0; }
 if (handle == nullptr) { return 0; }
'''
query='''win32::native_io_status_block io_status; u32 mode=0;
 i32 status=win32::NtQueryInformationFile(handle,&io_status,&mode,4,16);
 if (status != 0) { return 0; }
'''
write='''u32 count=0; discard win32::WriteFile(handle,"abc",3,&count,nullptr);'''
console='''u32 count=0; if (win32::WriteConsoleA(handle,"abc",3,&count,nullptr)==win32::BOOL::FALSE) { return 0; }
 if (count > 3) { discard *((mut char*)handle); }'''
cases={
 'unrelated_scoped_claim':('u32 output=0; discard unrelated_native(nullptr,&output);','scoped synchronous I/O'),
 'abstract_read_before_observation':('u32 value=1; discard bad_before_output(&value);','successfully observed on this path'),
 'abstract_read_after_without_output':('u32 value=1; discard bad_after_unobserved_output(&value);','successfully observed on this path'),
 'abstract_read_after_unspecified_output':('u32 value=1; discard bad_after_unspecified_output(&value);','successfully observed on this path'),
 'queried_sync_on_same_handle':(borrow+query+'if ((mode & (u32)0x30)==0) { return 0; }'+write,None),
 'actual_standard_writer':('discard console_check::write_native_console(0xfffffff5,"abc",3);',None),
 'queried_sync_reversed_mask':(borrow+query+'if (((u32)0x30 & mode)==0) { return 0; }'+write,None),
 'borrow_without_mode':(borrow+write,'proved synchronous handle'),
 'query_failure_no_grant':(borrow+query.replace('status != 0','status == 0')+write,'proved synchronous handle'),
 'query_never_returns_pending':(borrow+query.replace('if (status != 0) { return 0; }','if (status == (i32)0x103) { i32* bad=nullptr; discard *bad; }'),None),
 'console_mode_is_not_sync_file_capability':(borrow+'u32 mode=0; if (win32::GetConsoleMode(handle,&mode)==win32::BOOL::FALSE) { return 0; }'+write,'proved synchronous handle'),

 'queried_async_not_sync':(borrow+query+'if ((mode & (u32)0x30)!=0) { return 0; }'+write,'proved synchronous handle'),
 'query_success_but_unchecked_mode':(borrow+query+write,'proved synchronous handle'),
 'replacement_mode_not_a_proof':(borrow+query+'mode=(u32)0x30;'+write,'proved synchronous handle'),
 'query_wrong_information_class':(borrow+query.replace('4,16','4,15'),'only FileModeInformation is modeled'),
 'query_null_output':(borrow+query.replace('&mode,4,16','nullptr,4,16'),'null'),
 'console_count_bound':(borrow+console,None),
 'console_read_range_oob':(borrow+console.replace('"abc",3','"abc",5'),'storage range'),
 'console_reserved_argument':(borrow+console.replace('&count,nullptr','&count,&count'),'null reserved argument'),
 'console_failure_count_not_known':(borrow+console.replace('{ return 0; }','{ discard count; return 0; }',1),'initialized'),
}
with tempfile.TemporaryDirectory(prefix='win32-console-output-') as name:
 root=Path(name); (root/'cinnabar.yaml').write_text(manifest)
 for key,(body,expected) in cases.items():
  (root/'main.cb').write_text(base+entry.replace('BODY',body))
  checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
  output=checked.stdout+checked.stderr
  assert (checked.returncode==0 if expected is None else checked.returncode!=0 and expected in output),(key,output)
  print(key,'PASS',flush=True)

# Same spelling and system ABI are not a native Windows guarantee on Linux.
with tempfile.TemporaryDirectory(prefix="scoped-io-wrong-target-") as name:
 root=Path(name)
 (root/"cinnabar.yaml").write_text(manifest.replace("x86_64-pc-windows-msvc","x86_64-unknown-linux-gnu").replace("std::platform::Windows","std::platform::Linux").replace("type: executable","type: object"))
 (root/"main.cb").write_text('''extern "intrinsic" fn abstract_require_scoped_synchronous_io();
extern "system" abstract fn GetConsoleMode(mut void* handle, mut u32* mode) -> i32 {
    abstract_require_scoped_synchronous_io();
    return GetConsoleMode(handle,mode);
}
fn main(i32 argc, char** argv) -> i32 {
    u32 mode=0;
    discard GetConsoleMode(nullptr,&mode);
    return 0;
}
''')
 checked=subprocess.run([compiler,"--batch","check","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
 output=checked.stdout+checked.stderr
 assert checked.returncode!=0 and "scoped synchronous I/O is only available for the Windows target" in output,output
 print("non_windows_scoped_claim PASS",flush=True)
