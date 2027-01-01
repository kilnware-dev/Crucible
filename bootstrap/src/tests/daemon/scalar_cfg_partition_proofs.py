"""Actual acyclic CFG admission retains disjoint switch classifier cases."""
from pathlib import Path
import os, re, subprocess, sys, tempfile

compiler=Path(sys.argv[1]).resolve(); repo=Path(__file__).resolve().parents[4]
source=(repo/'libs/std/platform/win32/io/file.cb').read_text()
constants='\n'.join(line for line in source.splitlines() if 'meta const u32 native_error_' in line)
start=source.index('    fn native_output_failure_kind(');end=source.index('    // Synchronous file',start)
classifier=source[start:end]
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
base='include <std>; import <std::io>;\n'+constants+'\n'+classifier
entry='''fn main(i32 argc,char** argv)->i32 {
    u32 code=(u32)argc;
    std::io::write_failure_kind kind=native_output_failure_kind(code);
    if(kind==std::io::write_failure_kind::unavailable) {
        if (BAD) { i32* bad=nullptr; discard *bad; }
    }
    return 0;
}
'''
cyclic='''fn cyclic(u32 code)->u32 { mut u32 i=0; while(i<2) { ++i; } if (code==1) { return 7; } return 0; }
fn main(i32 argc,char** argv)->i32 { u32 code=(u32)argc; u32 result=cyclic(code); if(result!=0 && result!=7) { i32* bad=nullptr; discard *bad; } return 0; }
'''
repeat=entry.replace('if (BAD) { i32* bad=nullptr; discard *bad; }','''std::io::write_failure_kind again=native_output_failure_kind(code);
        if(again!=kind) { i32* bad=nullptr; discard *bad; }''')
mutation=entry.replace('if (BAD) { i32* bad=nullptr; discard *bad; }','''mut u32 current=code;
        while(current>0) { current=current-1; if(current==4) { i32* bad=nullptr; discard *bad; } }
        ''')
unobserved=base+'''fn main(i32 argc,char** argv)->i32 { u32 code=(u32)argc; discard native_output_failure_kind(code); return 0; }'''
correlated=base+'''fn main(i32 argc,char** argv)->i32 {
    u32 code=(u32)argc;
    std::io::write_failure_kind first=native_output_failure_kind(code);
    std::io::write_failure_kind second=native_output_failure_kind(code);
    if(first!=second) { i32* bad=nullptr; discard *bad; }
    return 0;
}'''
cases=[('actual_switch_complete_hole_correlation',base+entry.replace('BAD','code!=2 && code!=3 && code!=6'),True,'native_output_failure_kind',True),
       ('actual_switch_interior_exclusion_first',base+entry.replace('BAD','code!=3 && code!=2 && code!=6'),True,'native_output_failure_kind',True),
       ('actual_switch_bad_selected_case',base+entry.replace('BAD','code==6'),False,'native_output_failure_kind',True),
       ('repeated_classifier_same_input',base+repeat,True,'native_output_failure_kind',True),
       ('two_uninspected_results_same_input',correlated,True,'native_output_failure_kind',True),
       ('discarded_classifier_does_not_fork',unobserved,True,'native_output_failure_kind',True),
       ('mutable_loop_value_not_old_union',base+mutation,False,'native_output_failure_kind',True),
       ('actual_cycle_not_partition_admitted',cyclic,True,'cyclic',False)]
with tempfile.TemporaryDirectory(prefix='actual-scalar-cfg-partition-') as name:
 root=Path(name); (root/'cinnabar.yaml').write_text(manifest)
 for label,text,accepted,function,acyclic in cases:
  (root/'main.cb').write_text(text)
  statuses=[]
  for mode in ('relation','union','partition'):
   env=os.environ.copy(); env['CRUCIBLE_PROOF_PROFILE']='calls'; env['CRUCIBLE_PROOF_SCALAR_PARTITION_TRACE']=function
   env.pop('CRUCIBLE_DISABLE_SCALAR_DISJUNCTION',None); env.pop('CRUCIBLE_DISABLE_SCALAR_RELATION',None)
   if mode!='relation': env['CRUCIBLE_DISABLE_SCALAR_RELATION']='1'
   if mode=='partition': env['CRUCIBLE_DISABLE_SCALAR_DISJUNCTION']='1'
   checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,env=env,timeout=60)
   output=checked.stdout+checked.stderr
   assert (checked.returncode==0)==accepted,(label,mode,output)
   if not accepted: assert 'CAT1010' in output,(label,mode,output)
   trace=next((line for line in output.splitlines() if line.startswith('PROOF_SCALAR_PARTITION function='+function+' ')),None)
   assert trace and f'acyclic={int(acyclic)}' in trace,(label,mode,output)
   amount=int(re.search(r'cases=(\d+)',trace).group(1))
   if acyclic:
    assert 'forward_numbering=0' in trace and amount>0,(label,mode,output)
    disjunction=[line for line in output.splitlines() if line.startswith('PROOF_SCALAR_DISJUNCTION function=')]
    relation=[line for line in output.splitlines() if line.startswith('PROOF_SCALAR_RELATION function=')]
    if mode=='partition': assert not disjunction and not relation,(label,output)
    elif mode=='union': assert not relation and any(int(re.search(r'exact_groups=(\d+)',line).group(1))<amount for line in disjunction),(label,output)
    else:
     assert relation and any('symbolic_results=1' in line for line in relation),(label,output)
     if label=='discarded_classifier_does_not_fork':
      end=next(line for line in output.splitlines() if line.startswith('PROOF_PROFILE end '))
      assert int(re.search(r'paths=(\d+)',end).group(1))==0,(label,output)
    profile=[line for line in output.splitlines() if 'PROOF_PROFILE callee ' in line and 'name='+function+' ' in line]
    assert any(int(re.search(r'scalar_summary_returns=(\d+)',line).group(1))>0 for line in profile),(label,output)
   else: assert amount==0,(label,output)
   statuses.append(bool(checked.returncode))
  assert statuses[0]==statuses[1]==statuses[2],(label,statuses)
  print(label,trace,'PASS',flush=True)
