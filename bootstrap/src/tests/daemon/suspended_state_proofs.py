"""Lossless queued-path representation: exact same-binary differential tests."""
from pathlib import Path
import os, re, subprocess, sys, tempfile

compiler=Path(sys.argv[1]).resolve(); repo=Path(__file__).resolve().parents[4]
manifest=f'''version: "2026.12"
defaults:
  profile: checked
  platform: windows
platforms:
  windows:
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
# Actual simultaneously live cells make the path state large; the non-scalar
# callee writes through the supplied pointer, so its branch-dependent effects
# cannot be replaced with a scalar-only result summary.
locals_='\n'.join(f'i32 live_{i}={i};' for i in range(512))
branches='\n'.join(f'if (choice=={i}) {{ *out={10+i}; return {i}; }}' for i in range(8))
base='include <clib>; import <clib>;\n'
positive=base+'''fn pick(i32 choice, mut i32* out)->i32 {
BRANCHES
*out=18; return 8;
}
fn relay(i32 choice,mut i32* out)->i32 {
    i32 code=pick(choice,out);
    if (code<0) { i32* bad=nullptr; discard *bad; }
    return code;
}
fn main(i32 argc,char** argv)->i32 {
LOCALS
    i32 out=0;
    i32 code=relay(argc,&out);
    if (out!=code+10 || live_0!=0 || live_511!=511) { i32* bad=nullptr; discard *bad; }
    return 0;
}
'''.replace('LOCALS',locals_).replace('BRANCHES',branches)
lifetime=base+'''fn pick(i32 choice, mut i32* out)->i32 {
BRANCHES
    discard $*out;
    clib::free(out);
    return 8;
}
fn relay(i32 choice,mut i32* out)->i32 {
    i32 code=pick(choice,out);
    if (code<0) { i32* bad=nullptr; discard *bad; }
    return code;
}
fn main(i32 argc,char** argv)->i32 {
LOCALS
    mut i32* p=(mut i32*)clib::malloc(4);
    if (p==nullptr) { return 0; }
    new i32(0) @ (p);
    i32 code=relay(argc,p);
    if (code==8) { return 0; }
    if (*p!=code+10 || live_511!=511) { i32* bad=nullptr; discard *bad; }
    discard $*p;
    clib::free(p);
    return 0;
}
'''.replace('LOCALS',locals_).replace('BRANCHES',branches)
cases=[('branch_value_correlations',positive,True),
       ('incorrect_branch_value',positive.replace('*out=15; return 5;','*out=99; return 5;'),False),
       ('branch_conditional_release',lifetime,True),
       ('stale_alias_after_release',lifetime.replace('if (code==8) { return 0; }','if (code==8) { discard *p; return 0; }'),False),
       ('terminating_leaf',positive.replace('if (choice==7) { *out=17; return 7; }','if (choice==7) { clib::abort(); }'),True)]
with tempfile.TemporaryDirectory(prefix='suspended-proof-state-') as name:
 root=Path(name); (root/'cinnabar.yaml').write_text(manifest)
 for label,source,accepted in cases:
  (root/'main.cb').write_text(source)
  outputs=[]
  for disabled in (False,True):
   env=os.environ.copy(); env['CRUCIBLE_PROOF_SUSPENDED_STATE_TRACE']='1'; env.pop('CRUCIBLE_DISABLE_SUSPENDED_STATE_PACKING',None)
   if disabled: env['CRUCIBLE_DISABLE_SUSPENDED_STATE_PACKING']='1'
   checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60,env=env)
   output=checked.stdout+checked.stderr
   assert (checked.returncode==0)==accepted,(label,disabled,output)
   if not accepted: assert 'CAT1010' in output,(label,disabled,output)
   traces=[line for line in output.splitlines() if line.startswith('PROOF_SUSPENDED_STATE ')]
   if not disabled and accepted:
    assert any('function=pick ' in line and int(re.search(r'shared_regions=(\d+)',line).group(1))>0 for line in traces),(label,output)
    assert any('function=relay ' in line and int(re.search(r'forwarded=(\d+)',line).group(1))>0 for line in traces),(label,output)
   if disabled: assert not traces,(label,output)
   outputs.append([line for line in output.splitlines() if 'error CAT' in line])
  assert outputs[0]==outputs[1],(label,outputs)
  print(label,'PASS',flush=True)
