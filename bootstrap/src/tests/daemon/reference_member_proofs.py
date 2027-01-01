"""Non-owning reference members are initialized alias slots, not owned referents."""
from pathlib import Path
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
    tests: true
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
base='''class Referent {
    i32 number;
    fn Referent() : this.number=7 {}
    fn ~Referent() {}
}
class View {
    Referent& first;
    Referent& second;
    fn View(Referent& value) : this.first=value, this.second=value {}
    fn ~View() {}
}
'''
def entry(body, declarations=base):
    return declarations+'fn main(i32 argc, char** argv)->i32 { '+body+' }\n'

bad='i32* bad=nullptr; discard *bad;'
fixture=base+'''#["test": "Reference holder"]
class Fixture {
    Referent referent;
    View view;
    fn Fixture() : this.view=View(this.referent) {}
    fn ~Fixture() {}
    #["test": "Nested reference holder"]
    class Nested {
        Referent& referent;
        fn Nested(Fixture& enclosing) : this.referent=enclosing.referent {}
        fn ~Nested() {}
        #["test"] fn value(this) ! bool { if(this.referent.number!=7) { raise true; } }
    }
}
fn main(i32 argc,char** argv)->i32 { return 0; }
'''
mutable_view=base+'''class MutableView {
    mut Referent& target;
    fn MutableView(mut Referent& value) : this.target=value {}
    fn ~MutableView() {}
}
'''
counted_destructor=('mut i32 destroyed=0;\n'+base).replace('fn ~Referent() {}','fn ~Referent() { ++destroyed; }')
cases=[
    ('mutable_reference_writes_actual_referent',entry('Referent value; MutableView view(@value); view.target.number=9; if(value.number!=9) { '+bad+' } return 0;',mutable_view),True),
    ('readonly_cannot_bind_mutable_member',entry('Referent value; MutableView view(value); return 0;',mutable_view.replace('fn MutableView(mut Referent& value)','fn MutableView(Referent& value)')),False),
    ('referent_destructor_runs_once',entry('Referent value; { View view(value); } if(destroyed!=0) { '+bad+' } discard $value; if(destroyed!=1) { '+bad+' } return 0;',counted_destructor),True),
    ('initialized_aliases',entry('Referent value; View view(value); if(view.first.number!=7 || view.second.number!=7) { '+bad+' } return 0;'),True),
    ('alias_observes_actual_mutation',entry('Referent value; View view(value); value.number=9; if(view.first.number!=9 || view.second.number!=9) { '+bad+' } return 0;'),True),
    ('destroy_slot_not_referent',entry('Referent value; { View view(value); } value.number=9; if(value.number!=9) { '+bad+' } return 0;'),True),
    ('dangling_view_cleanup_only',entry('Referent value; View view(value); discard $value; return 0;'),True),
    ('stale_referent_access',entry('Referent value; View view(value); discard $value; return view.first.number;'),False),
    ('destructor_stale_access',entry('Referent value; View view(value); discard $value; return 0;',base.replace('fn ~View() {}','fn ~View() { discard this.first.number; }')),False),
    ('actual_generated_nested_harness',fixture,True),
]
with tempfile.TemporaryDirectory(prefix='reference-member-proof-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    for label,source,accepted in cases:
        (path/'main.cb').write_text(source)
        checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
        output=checked.stdout+checked.stderr
        assert (checked.returncode==0)==accepted,(label,output)
        if label=='readonly_cannot_bind_mutable_member':
            assert 'mutable' in output and ('reference' in output or 'immutable' in output),(label,output)
        elif not accepted: assert 'CAT1010' in output and 'invalidated lifetime' in output,(label,output)
        print(label,'PASS',flush=True)
