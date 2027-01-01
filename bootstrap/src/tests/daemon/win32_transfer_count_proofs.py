"""Actual Win32 synchronous byte transfer contracts and output-slot correlations."""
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
# Actual shipped declarations, not fake Win32 implementations or native ABI
# stubs. The check target intentionally does not link any Windows symbols.
source=(repo/'libs/windows/io.cb').read_text()
bindings=source[source.index('namespace win32 {'):]
native_bindings = ('include <windows>; import <windows>;\n' if sys.platform=='win32' else
                   'include "types.cb"; import "types.cb";\n'+bindings)
base='''include <std>; import <std::memory>;
'''+native_bindings+'''extern "intrinsic" { fn abstract_observe_synchronous_handle(mut void* handle); }
extern "C" abstract fn observed_blocking_handle() -> mut void* {
    mut void* handle=observed_blocking_handle();
    if (handle == nullptr) { return handle; }
    abstract_observe_synchronous_handle(handle);
    return handle;
}
extern "C" abstract fn observed_unknown_handle() -> mut void* { return observed_unknown_handle(); }
'''
entry='''fn main(i32 argc, char** argv) -> i32 {
    mut void* handle=observed_blocking_handle();
    if (handle == nullptr) { return 0; }
    BODY
    return 0;
}
'''
heap='''mut u08* storage=(mut u08*)(std::malloc(4,#alignof(u08)) ?? { case mut void* value: yield value; default: return 0; });
    for (usize index=0; index<4; ++index) { new u08(void) @ (storage + index); }
    u32 count=0;
    discard win32::ReadFile(handle,storage,4,&count,nullptr);
    if (count == 1) { discard storage[0]; }
    for (usize index=0; index<4; ++index) { discard $storage[index]; }
    std::free(storage);'''
cases={
 'native_write_count_bound':('''u32 count=0;
     discard win32::WriteFile(handle,"abc",3,&count,nullptr);
     if (count > 3) { discard *((mut char*)handle); }''',None),
 'native_read_count_bound':('''u08[4] bytes; u32 count=0;
     discard win32::ReadFile(handle,&bytes[0],4,&count,nullptr);
     if (count > 4) { discard *((mut char*)handle); }''',None),
 'native_read_partial_prefix':(heap,None),
 'native_read_uninitialized_tail':(heap.replace('discard storage[0]','discard storage[1]'),'initialized'),
 'native_write_oob':('u32 count=0; discard win32::WriteFile(handle,"abc",5,&count,nullptr);','storage range'),
 'native_read_oob':('u08[4] bytes; u32 count=0; discard win32::ReadFile(handle,&bytes[0],5,&count,nullptr);','storage range'),
 'native_null_count':('discard win32::WriteFile(handle,"abc",3,nullptr,nullptr);','null'),
 'native_count_alias':('u32 count=1; discard win32::WriteFile(handle,&count,4,&count,nullptr);','must not overlap'),
 'native_zero_count':('u32 count=1; discard win32::WriteFile(handle,nullptr,0,&count,nullptr); if (count != 0) { discard *((mut char*)handle); }',None),
 'native_unknown_mode':('mut void* other=observed_unknown_handle(); if (other == nullptr) { return 0; } u32 count=0; discard win32::WriteFile(other,"abc",3,&count,nullptr);','proved synchronous handle'),
 'native_overlapped_unmodeled':('u32 count=0; u32 overlapped=0; discard win32::WriteFile(handle,"abc",3,&count,&overlapped);','overlapped native I/O'),
 'native_seek':('discard win32::SetFilePointerEx(handle,0,nullptr,0);',None),
 'native_seek_output_unmodeled':('i64 position=0; discard win32::SetFilePointerEx(handle,0,&position,0);','native seek output position'),
}
with tempfile.TemporaryDirectory(prefix='win32-transfer-count-') as name:
 path=Path(name); (path/'cinnabar.yaml').write_text(manifest); (path/'types.cb').write_bytes((repo/'libs/windows/types.cb').read_bytes())
 for key,(body,expected) in cases.items():
  (path/'main.cb').write_text(base+entry.replace('BODY',body))
  checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
  output=checked.stdout+checked.stderr
  assert (checked.returncode==0 if expected is None else checked.returncode!=0 and expected in output),(key,output)
  print(key,'PASS',flush=True)
