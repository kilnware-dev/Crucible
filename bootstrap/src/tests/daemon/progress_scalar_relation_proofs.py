"""Fresh exact scalar relations inside checked progress replay, not carried facts."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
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
base='''enum class category : u08 { selected, other }
fn classify(u32 code) -> category {
    if(code==2 || code==4 || code==8 || code==12 || code==20) { return category::selected; }
    return category::other;
}
fn tagged() -> void | u32 { return; }
fn exercise() -> i32 {
    mut u32 i=0;
    BEFORE
    while(i<20) {
        u32 code=i+1;
        category first=classify(code);
        BODY
        discard tagged();
        ++i;
    }
    return 0;
}
fn main(i32 argc,char** argv)->i32 { return exercise(); }
'''
null='i32* bad=nullptr; discard *bad;'
# The first concrete iteration has exact code; on the second header, normal
# source replay sees an arbitrary fresh i+1. The repeated classifier and holes
# are real proof observations, not synthetic state-table assertions.
cases=[
    ('same_input','',f'category second=classify(code); if(first!=second) {{ {null} }}',True,True),
    ('interior_holes','',f'if(first==category::selected && code!=2 && code!=4 && code!=8 && code!=12 && code!=20) {{ {null} }}',True,True),
    ('real_category_failure','',f'if(first==category::selected && code==8) {{ {null} }}',False,False),
    ('mutated_input','',f'mut u32 other=code; other=3; category second=classify(other); if(first!=second) {{ {null} }}',False,False),
    ('retained_category','mut category saved=category::other;','saved=first;',True,False),
    ('retained_category_checked','mut category saved=category::other;',f'if(i==2 && saved!=category::selected) {{ {null} }} saved=first;',True,False),
    ('retained_category_failure','mut category saved=category::other;',f'if(i==2 && saved==category::selected) {{ {null} }} saved=first;',False,False),
    ('actual_side_exit','', 'if(first==category::selected) { return 7; }',True,True),
    ('side_exit_failure','', 'if(first==category::selected) { return 7; }',False,True),
]
with tempfile.TemporaryDirectory(prefix='progress-scalar-relation-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    for label,before,body,accepted,inducted in cases:
        source=base.replace('BEFORE',before).replace('BODY',body)
        if label=='side_exit_failure': source=source.replace('return exercise();',f'if(exercise()==7) {{ {null} }} return 0;')
        (path/'main.cb').write_text(source)
        for disabled in (False,True):
            env=os.environ.copy(); env['CRUCIBLE_PROGRESS_TRACE']='exercise'; env['CRUCIBLE_PROOF_SCALAR_PARTITION_TRACE']='classify'
            env.pop('CRUCIBLE_DISABLE_PROGRESS_SCALAR_RELATION',None)
            if disabled: env['CRUCIBLE_DISABLE_PROGRESS_SCALAR_RELATION']='1'
            checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,env=env,timeout=30)
            output=checked.stdout+checked.stderr
            assert (checked.returncode==0)==accepted,(label,disabled,output)
            if not accepted: assert 'CAT1010' in output and 'null has no such proof' in output,(label,disabled,output)
            actual_relation=any('PROOF_SCALAR_RELATION function=classify ' in line and 'progress=1' in line for line in output.splitlines())
            assert actual_relation!=disabled,(label,disabled,output)
            if not disabled:
                assert ('PROOF_PROGRESS_TRACE accepted' in output)==inducted,(label,output)
        print(label,'PASS',flush=True)
