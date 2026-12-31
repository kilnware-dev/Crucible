"""Bounded integral terminator proof and native in-place mutation; no runtime mock implementation."""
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
base='''include <std>; import <std::memory>;
include <clib>; import <clib>;
extern "intrinsic" {
    template<typename T> fn abstract_read_terminated_elements(T* pointer);
    template<typename T> fn abstract_require_writable_terminated_elements(mut T* pointer);
    template<typename T> fn abstract_observe_terminated_mutation(mut T* pointer);
}
extern "C" abstract fn read_wide(wchar* text) -> i32 {
    abstract_read_terminated_elements<wchar>(text);
    return read_wide(text);
}
extern "C" abstract fn mutate_wide(mut wchar* text) -> i32 {
    abstract_require_writable_terminated_elements<wchar>(text);
    i32 status = mutate_wide(text);
    abstract_observe_terminated_mutation<wchar>(text);
    return status;
}
'''
heap='''if (argc < 1 || argc > 512) { return 0; }
    usize count=(usize)argc;
    mut wchar* text=(mut wchar*)(std::malloc(count*#sizeof(wchar),#alignof(wchar)) ?? { case mut void* value: yield value; default: return 0; });
    for (usize index=0; index<count; ++index) { new wchar(void) @ (text + index); }
    clib::memset(text,65,count*#sizeof(wchar));
    text[count - 1] = (wchar)0;
    discard read_wide(text);
    for (usize index=0; index<count; ++index) { discard $text[index]; }
    std::free(text);'''
cases={
 'literal':('discard read_wide(L"abc");',None),
 'large_literal':('discard read_wide(L"'+'a'*4100+'");',None),
 'fixed_terminator':('wchar[3] text; text[0]=(wchar)65; text[1]=(wchar)66; text[2]=(wchar)0; discard read_wide(&text[0]);',None),
 'missing_terminator':('wchar[2] text; text[0]=(wchar)65; text[1]=(wchar)66; discard read_wide(&text[0]);','proved reachable zero'),
 'readonly_mutation':('discard mutate_wide((mut wchar*)L"abc");','readonly qualification'),
 'mutation_preserves_lifetimes':('wchar[3] text; text[0]=(wchar)65; text[1]=(wchar)66; text[2]=(wchar)0; discard mutate_wide(&text[0]); discard text[0];',None),
 'mutation_loses_terminator':('wchar[3] text; text[0]=(wchar)65; text[1]=(wchar)66; text[2]=(wchar)0; discard mutate_wide(&text[0]); discard read_wide(&text[0]);','proved reachable zero'),
 'mutation_preserves_later_zero':('wchar[4] text; text[0]=(wchar)65; text[1]=(wchar)0; text[2]=(wchar)66; text[3]=(wchar)0; discard mutate_wide(&text[0]); discard read_wide(&text[0]);',None),
 'symbolic_terminator':(heap,None),
 'zero_after_uninitialized_gap':(heap.replace('clib::memset(text,65,count*#sizeof(wchar));','').replace('argc < 1','argc < 2'),'proved reachable zero'),
}
with tempfile.TemporaryDirectory(prefix='native-terminated-elements-') as name:
 path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
 for key,(body,expected) in cases.items():
  (path/'main.cb').write_text(base+'fn main(i32 argc, char** argv) -> i32 { '+body+' return 0; }\n')
  checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
  output=checked.stdout+checked.stderr
  assert (checked.returncode==0 if expected is None else checked.returncode!=0 and expected in output),(key,output)
  print(key,'PASS',flush=True)
