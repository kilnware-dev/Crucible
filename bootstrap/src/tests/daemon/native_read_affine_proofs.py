"""Deep no-wrap native literal range cancellation, and distinct invalid ends."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve(); repo=Path(__file__).resolve().parents[4]
manifest=f'''version: "2026.12"
defaults:
  profile: checked
  platform: native
platforms:
  native:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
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
base='''include <std>; import <std::limits>; import <std::numbers>; include <windows>; import <windows>;
fn main(i32 argc,char** argv)->i32 {
    win32::HANDLE handle=win32::GetStdHandle(0xfffffff5);
    if(handle==(win32::HANDLE)(ptrdiff)-1 || handle==nullptr) { return 0; }
    mut usize offset=0;
    STEPS
    char* base="0123456789ABCDEF0123456789ABCDE";
    char* start=base+offset;
    EXTRA
    u32 count=COUNT;
    u32 written=0;
    discard win32::WriteConsoleA(handle,start,count,&written,nullptr);
    return 0;
}
'''
# The native results are separate immutable unknowns. Each actual source guard
# proves an increment in [0,1], so every addition is no-wrap, independently of
# the final read. The literal contains 31 bytes and its actual NUL (32 total).
cases=[
    ('short_exact',3,'','(u32)((usize)32-offset)',True,True),
    ('deep_exact',18,'','(u32)((usize)32-offset)',True,False),
    ('one_byte_overrun',18,'','(u32)((usize)33-offset)',False,False),
    ('different_origin',18,'usize different=(usize)(u32)win32::GetLastError(); if(different>1 || offset<different) { return 0; }','(u32)((usize)32-(offset-different))',False,False),
    ('narrowing_wrap',18,'u08 narrow=(u08)(offset+(usize)250); if((usize)narrow>32) { return 0; }','(u32)((usize)32-(usize)narrow)',False,False),
]
with tempfile.TemporaryDirectory(prefix='native-read-affine-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    for label,depth,extra,count,enabled_accept,disabled_accept in cases:
        steps='\n    '.join(f'u32 amount{i}=(u32)win32::GetLastError(); if(amount{i}>1) {{ return 0; }} offset+=(usize)amount{i};' for i in range(depth))
        (path/'main.cb').write_text(base.replace('STEPS',steps).replace('EXTRA',extra).replace('COUNT',count))
        for disabled in (False,True):
            env=os.environ.copy(); env['CRUCIBLE_NATIVE_READ_TRACE']='1'
            env.pop('CRUCIBLE_DISABLE_READ_AFFINE_CANONICAL',None)
            if disabled: env['CRUCIBLE_DISABLE_READ_AFFINE_CANONICAL']='1'
            checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,env=env,timeout=30)
            output=checked.stdout+checked.stderr
            expected=disabled_accept if disabled else enabled_accept
            assert (checked.returncode==0)==expected,(label,disabled,output)
            if not expected: assert 'CAT1010' in output and 'native read requires proved byte-range provenance' in output,(label,disabled,output)
            recovered='literal canonical affine end accepted' in output
            assert recovered==(label=='deep_exact' and not disabled),(label,disabled,output)
            if recovered: assert 'canonical_terms=0' in output,(label,output)
        print(label,'PASS',flush=True)
