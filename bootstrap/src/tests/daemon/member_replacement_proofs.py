"""Built-in member replacement ends the old object, not its storage slot."""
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
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
header='''class Value { i32 n; fn Value() : this.n = 0 {} fn Value(i32 n) : this.n = n {} }
class Holder { Value member; }
'''
base='Holder h; Value parsed=Value(7); h.member = $parsed; '
custom='''class Value {
    mut i32* marker;
    i32 n;
    fn Value() : this.marker = nullptr, this.n = 0 {}
    fn Value(mut i32* marker, i32 n) : this.marker = marker, this.n = n {}
    fn ~Value() { if (this.marker != nullptr) { *this.marker = *this.marker + this.n; } }
}
class Holder { Value member; }
fn main(i32 argc, char** argv) -> i32 {
    i32 marker=0;
    {
        Holder h;
        Value first=Value(&marker,3);
        h.member=$first;
        Value second=Value(&marker,7);
        h.member=$second;
        if(marker!=3 || h.member.n!=7) { mut i32* bad=nullptr; *bad=1; }
    }
    if(marker!=10) { mut i32* bad=nullptr; *bad=1; }
    return 0;
}
'''
def entry(body): return header+'fn main(i32 argc,char** argv)->i32 { '+body+' }'
cases=[
    ('fresh-direct-member',entry(base+'return h.member.n-7;'),None),
    ('fresh-member-pointer',entry(base+'Value* fresh=&h.member; if(fresh->n!=7) { mut i32* bad=nullptr; *bad=1; } return 0;'),None),
    ('repeated-member-replacement',entry(base+'Value again=Value(9); h.member=$again; if(h.member.n!=9) { mut i32* bad=nullptr; *bad=1; } return 0;'),None),
    ('old-complete-member-alias',entry('Holder h; Value* old=&h.member; Value parsed=Value(7); h.member=$parsed; return old->n;'),'invalidated lifetime'),
    ('old-child-member-alias',entry('Holder h; i32* old=&h.member.n; Value parsed=Value(7); h.member=$parsed; return *old;'),'invalidated lifetime'),
    ('old-alias-after-second-replacement',entry(base+'Value* old=&h.member; Value again=Value(9); h.member=$again; return old->n;'),'invalidated lifetime'),
    ('actual-destructor-responsibility',custom,None),
    ('repeated-fresh-assignment-temporary',entry('Value local=Value(1); for(i32 i=0;i<2;++i) { local=Value(i); } if(local.n!=1) { mut i32* bad=nullptr; *bad=1; } return 0;'),None),
    ('fresh-temporary-transfers-destructor-responsibility',custom.replace('Holder h;\n        Value first=Value(&marker,3);\n        h.member=$first;\n        Value second=Value(&marker,7);\n        h.member=$second;\n        if(marker!=3 || h.member.n!=7)', 'Value local;\n        local=Value(&marker,3);\n        local=Value(&marker,7);\n        if(marker!=3 || local.n!=7)'),None),
    ('fresh-assignment-temporary-exposed',entry('Value local; local=Value(7); return local.n;').replace('fn Value(i32 n) : this.n = n {}','fn Value(i32 n) : this.n = n { discard (usize)&this; }'),'exact fresh unescaped complete temporary'),
    ('fresh-direct-local',entry('Value local=Value(1); Value parsed=Value(7); local=$parsed; if(local.n!=7) { mut i32* bad=nullptr; *bad=1; } return 0;'),None),
    ('repeated-local-replacement',entry('Value local=Value(1); Value first=Value(7); local=$first; Value second=Value(9); local=$second; if(local.n!=9) { mut i32* bad=nullptr; *bad=1; } return 0;'),None),
    ('local-replacement-conditional',entry('Value local=Value(1); if(argc>1) { Value parsed=Value(7); local=$parsed; if(local.n!=7) { mut i32* bad=nullptr; *bad=1; } } else { if(local.n!=1) { mut i32* bad=nullptr; *bad=1; } } return 0;'),None),
    ('old-complete-local-pointer',entry('Value local=Value(1); Value* old=&local; Value parsed=Value(7); local=$parsed; return old->n;'),'invalidated lifetime'),
    ('old-local-child-pointer',entry('Value local=Value(1); i32* old=&local.n; Value parsed=Value(7); local=$parsed; return *old;'),'invalidated lifetime'),
    ('old-complete-local-reference',entry('Value local=Value(1); Value& old=local; Value parsed=Value(7); local=$parsed; return old.n;'),'invalidated lifetime'),
    ('local-replacement-owner-bits-escape',entry('Value local=Value(1); discard (usize)&local; Value parsed=Value(7); local=$parsed; return local.n;'),'actual live writable lexical owning slot'),
    ('local-replacement-retained-slot-publication',entry('Value local=Value(1); Value* slot=nullptr; discard (usize)&slot; slot=&local; Value parsed=Value(7); local=$parsed; return local.n;'),'actual live writable lexical owning slot'),
    ('receiver-captured-before-local-replacement',
        entry('Value local=Value(1); return local.read((select() ?? { case i32 v: Value parsed=Value(7); local=$parsed; yield v; default: return 0; }));')
            .replace('fn Value() :', 'fn read(this,i32 ignored)->i32 { return this.n; } fn Value() :')
            .replace('fn main(', 'class failure {} fn select()->i32 | failure { return 1; } fn main('),
        'invalidated lifetime'),
    ('local-scope-retirement',entry('Value* old=nullptr; { Value local=Value(1); Value parsed=Value(7); local=$parsed; old=&local; } return old->n;'),'invalidated lifetime'),
]
for name,source,diagnostic in cases:
    with tempfile.TemporaryDirectory(prefix='member-replacement-'+name) as tmp:
        root=Path(tmp); config=root/'cinnabar.yaml'; config.write_text(manifest); (root/'main.cb').write_text(source)
        result=subprocess.run([str(compiler),'--batch','check',str(config),'app'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
        assert (result.returncode==0 if diagnostic is None else result.returncode!=0 and 'CAT1010' in result.stdout and diagnostic in result.stdout),(name,result.stdout)
        print(name,'PASS',flush=True)
