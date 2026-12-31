"""Actual Win32 attribute-list native-in-backing lifetime and retained handle array obligations."""
from pathlib import Path
import subprocess, sys, tempfile
compiler=Path(sys.argv[1]).resolve(); repo=Path(__file__).resolve().parents[4]
platform='Windows' if sys.platform=='win32' else 'Linux'
triple='x86_64-pc-windows-msvc' if sys.platform=='win32' else 'x86_64-unknown-linux-gnu'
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
source=(repo/'libs/std/platform/win32/process.cb').read_text()
bindings=source[source.index('namespace win32 {'):source.index('\nnamespace std {')]
base='''include <std>; import <std::memory>;
include <clib>; import <clib>;
include "types.cb"; import "types.cb";
include "concurrency.cb"; import "concurrency.cb";
'''+bindings
body='''win32::HANDLE source=win32::GetStdHandle(0xfffffff5);
 if (source == nullptr || (usize)source == (usize)(ptrdiff)-1) { return 0; }
 win32::HANDLE process=win32::GetCurrentProcess();
 win32::HANDLE duplicate;
 if (win32::DuplicateHandle(process,source,process,&duplicate,0,win32::BOOL::TRUE,2)==win32::BOOL::FALSE) { return 0; }
 win32::HANDLE[1] handles;
 handles[0]=duplicate;
 usize bytes=0;
 discard win32::InitializeProcThreadAttributeList(nullptr,1,0,&bytes);
 if (bytes == 0) { if (win32::CloseHandle(duplicate)==win32::BOOL::FALSE) { clib::abort(); } return 0; }
 mut void* list=std::malloc(bytes,(#sizeof(mut void*) * 2)) ?? { case mut void* value: yield value; default: if (win32::CloseHandle(duplicate)==win32::BOOL::FALSE) { clib::abort(); } return 0; };
 if (win32::InitializeProcThreadAttributeList(list,1,0,&bytes)==win32::BOOL::FALSE) { std::free(list); if (win32::CloseHandle(duplicate)==win32::BOOL::FALSE) { clib::abort(); } return 0; }
 win32::BOOL status=win32::UpdateProcThreadAttribute(list,0,0x00020002,&handles[0],#sizeof(win32::HANDLE),nullptr,nullptr);
 BEFORE_DELETE
 win32::DeleteProcThreadAttributeList(list);
 AFTER_DELETE
 std::free(list);
 if (win32::CloseHandle(duplicate)==win32::BOOL::FALSE) { clib::abort(); }
 return 0;'''
process_call = """wchar[2] command; command[0]=(wchar)65; command[1]=(wchar)0;
 win32::process_startup_info_ex startup;
 STARTUP
 win32::process_information child;
 if (win32::CreateProcessW(L"app",&command[0],nullptr,nullptr,INHERIT,FLAGS,nullptr,nullptr,&startup,&child)!=win32::BOOL::FALSE) {
     if (win32::CloseHandle(child.thread)==win32::BOOL::FALSE) { clib::abort(); }
     if (win32::CloseHandle(child.process)==win32::BOOL::FALSE) { clib::abort(); }
 }"""
normal=process_call.replace('STARTUP','startup.startup.cb=(u32)#sizeof(win32::process_startup_info);').replace('INHERIT','win32::BOOL::FALSE').replace('FLAGS','0')
extended=process_call.replace('STARTUP',"""startup.startup.cb=(u32)#sizeof(win32::process_startup_info_ex);
 startup.startup.flags=0x100;
 startup.attributes=list;
 startup.startup.input=duplicate; startup.startup.output=duplicate; startup.startup.error=duplicate;""").replace('INHERIT','win32::BOOL::TRUE').replace('FLAGS','0x00080000').replace('{ clib::abort(); }','{ win32::DeleteProcThreadAttributeList(list); clib::abort(); }')
cases={
 'actual_attribute_list':(body,None),
 'normal_startup':(normal+' return 0;',None),
 'extended_startup':(body.replace('BEFORE_DELETE','if (status!=win32::BOOL::FALSE) { '+extended+' }'),None),
 'bad_startup_size':(normal.replace('#sizeof(win32::process_startup_info)','1')+' return 0;','normal startup requires'),
 'unterminated_command':(normal.replace('command[1]=(wchar)0','command[1]=(wchar)66')+' return 0;','proved reachable zero'),
 'unretained_standard_handle':(body.replace('BEFORE_DELETE','if (status!=win32::BOOL::FALSE) { '+extended.replace('startup.startup.error=duplicate','startup.startup.error=source')+' }'),'retained live handle array'),
 'failed_install_cannot_launch':(body.replace('BEFORE_DELETE','if (status==win32::BOOL::FALSE) { '+extended+' }'),'successfully installed'),
 'ended_attribute_cannot_launch':(body.replace('AFTER_DELETE','if (status!=win32::BOOL::FALSE) { '+extended+' }'),'live object'),
 'free_live_opaque':(body.replace('BEFORE_DELETE','std::free(list);'),'placement-constructed objects'),
 'opaque_memory_access':(body.replace('BEFORE_DELETE','clib::memset(list,0,1);'),'native opaque'),
 'double_initialize':(body.replace('BEFORE_DELETE','discard win32::InitializeProcThreadAttributeList(list,1,0,&bytes);'),'vacant checked backing'),
 'noninheritable_handle':(body.replace('win32::BOOL::TRUE,2','win32::BOOL::FALSE,2'),'inheritable handles'),
 'retained_array_mutation':(body.replace('BEFORE_DELETE','handles[0] = nullptr;'),'retained'),
 'retained_handle_close':(body.replace('BEFORE_DELETE','discard win32::CloseHandle(duplicate);'),'retained handle'),
 'failed_update_still_retains':(body.replace('BEFORE_DELETE','if (status == win32::BOOL::FALSE) { handles[0] = nullptr; }'),'retained'),
 'released_array_after_delete':(body.replace('AFTER_DELETE','handles[0] = nullptr;'),None),
 'attribute_array_overrun':(body.replace('#sizeof(win32::HANDLE),nullptr,nullptr','2*#sizeof(win32::HANDLE),nullptr,nullptr'),'typed pointer storage'),
 'stale_opaque_after_delete':(body.replace('AFTER_DELETE','discard win32::UpdateProcThreadAttribute(list,0,0x00020002,&handles[0],#sizeof(win32::HANDLE),nullptr,nullptr);'),'live object'),
}
with tempfile.TemporaryDirectory(prefix='win32-native-opaque-process-') as name:
 root=Path(name); (root/'cinnabar.yaml').write_text(manifest)
 for file in ('types.cb','concurrency.cb'):(root/file).write_bytes((repo/'libs/windows'/file).read_bytes())
 for key,(fixture,expected) in cases.items():
  fixture=fixture.replace('BEFORE_DELETE','').replace('AFTER_DELETE','')
  (root/'main.cb').write_text(base+'fn main(i32 argc, char** argv) -> i32 { '+fixture+' }\n')
  checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
  output=checked.stdout+checked.stderr
  assert (checked.returncode==0 if expected is None else checked.returncode!=0 and expected in output),(key,output)
  print(key,'PASS',flush=True)
