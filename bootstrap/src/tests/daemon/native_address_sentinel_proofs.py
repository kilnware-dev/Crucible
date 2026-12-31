"""Native pointer sentinel representation survives abstract observation, without inventing backing."""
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
base='''extern "C" abstract fn native_result() -> mut void* {
    mut void* handle = native_result();
    if (handle == (mut void*)(ptrdiff)-1) { return handle; }
    return handle;
}
'''
# The symbol declaration is not linked or executed: this fixture checks the
# same generic native pointer result branch used by Win32 APIs and mmap.
cases={
 'native_failure_bits':('''mut void* handle=native_result();
     if (handle == (mut void*)(ptrdiff)-1) {
        if ((usize)handle != (usize)(ptrdiff)-1) { discard *((mut char*)handle); }
     } else if ((usize)handle == (usize)(ptrdiff)-1) { discard *((mut char*)handle); }''',None),
 'native_failure_memory_rejected':('''mut void* handle=native_result();
     if (handle == (mut void*)(ptrdiff)-1) { discard *((mut char*)handle); }''','sentinel'),
 'native_success_not_backing':('''mut void* handle=native_result();
     if (handle == (mut void*)(ptrdiff)-1) { return 0; }
     discard *((mut char*)handle);''','lifetime'),
 'narrow_integer_not_all_ones':('''mut void* narrow=(mut void*)(i32)-1;
     if (narrow != (mut void*)(ptrdiff)-1) { discard *((mut char*)narrow); }''','live region'),
}
with tempfile.TemporaryDirectory(prefix='native-address-sentinel-') as name:
 root=Path(name); (root/'cinnabar.yaml').write_text(manifest)
 for key,(body,expected) in cases.items():
  (root/'main.cb').write_text(base+'fn main(i32 argc, char** argv) -> i32 { '+body+' return 0; }\n')
  checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
  output=checked.stdout+checked.stderr
  assert (checked.returncode==0 if expected is None else checked.returncode!=0 and expected in output),(key,output)
  print(key,'PASS',flush=True)
