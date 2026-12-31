"""Source-derived straight-line summaries retain aliasing and lifetime obligations."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
sys.path.insert(0,str(Path(__file__).resolve().parents[4] / 'tests'))
from shell_runner import Shell
manifest='''version: "2026.12"
project:
  name: LocalLinearSummaries
default_target: app
defaults:
  profile: proof
profiles:
  proof:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
box_header='''class box {
    i32 value;
    fn box(i32 value) : this.value = value {}
    fn set(mut this, i32 value) { this.value = value; }
    fn get(this) -> i32 { return this.value; }
    fn pointer(this) -> i32* { return &this.value; }
}
'''
box=box_header+'''fn main(i32 argc, char** argv) -> i32 {
    box object(1);
'''+''.join(f'    @object.set({i});\n    if (object.get() != {i}) {{ return 1; }}\n' for i in range(1,151))+'''    return 0;
}
'''
alias='''fn update(mut i32* first, mut i32* second) -> i32 {
    *first = 1;
    *second = 2;
    return *first;
}
fn main(i32 argc, char** argv) -> i32 {
    i32 first=0;
    i32 second=0;
    if (update(&first,&second) != 1) { return 1; }
    return update(&first,&first) - 2;
}
'''
read='''fn read(i32* ptr) -> i32 { return *ptr; }
fn main(i32 argc, char** argv) -> i32 {
    i32 value=7;
    if (read(&value) != 7) { return 1; }
    value=9;
    return read(&value)-9;
}
'''
escape='''fn escape() -> i32* { i32 local=7; return &local; }
fn main(i32 argc, char** argv) -> i32 { return *escape(); }
'''
ended=box_header+'''fn main(i32 argc, char** argv) -> i32 {
    i32* ptr = nullptr;
    { box object(7); ptr = object.pointer(); }
    return *ptr;
}
'''
cases=[('repeated_receiver_read_write',box,None,300),
       ('ordered_alias_writes',alias,None,2),
       ('reads_current_memory',read,None,2),
       ('null_input_rejected',read.replace('return read(&value)-9;','return read(nullptr);'),'null has no such proof',0),
       ('escaping_local_rejected',escape,'invalidated lifetime',0),
       ('borrowed_member_after_scope',ended,'invalidated lifetime',0)]
for name,source,diagnostic,count in cases:
    with tempfile.TemporaryDirectory(prefix='linear-summary-'+name) as tmp:
        project=Path(tmp);(project/'main.cb').write_text(source);(project/'cinnabar.yaml').write_text(manifest)
        binary=project/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
        command=[str(compiler),'--batch','build','cinnabar.yaml','app']
        if diagnostic:
            r=subprocess.run(command,cwd=project,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
            assert r.returncode!=0 and 'CAT1010' in r.stdout and diagnostic in r.stdout,(name,r.stdout)
            assert not binary.exists(),name
        else:
            with Shell([str(compiler),'--plain','--no-lsp',str(project/'cinnabar.yaml')],project,30) as shell:
                shell.wait_for(lambda data:b'[app] Build succeeded' in data)
                report=json.loads(next(line for line in shell.command('proofs app').decode().splitlines() if line.startswith('{')))
                stats=report['localLinearSummaries']
                assert stats['applications']>=count and stats['compiled']<=4,(name,stats)
                assert shell.finish().returncode==0
                print(name,stats,flush=True)
            assert subprocess.run([str(binary)],timeout=10).returncode==0,name
            digest=hashlib.sha256(binary.read_bytes()).digest()
            (project/'cinnabar.yaml').write_text(manifest.replace('proofs: true','proofs: false'))
            r=subprocess.run(command,cwd=project,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
            assert r.returncode==0,(name,r.stdout)
            assert digest==hashlib.sha256(binary.read_bytes()).digest(),(name,'proofs changed emitted code')
        print(name,'PASS',flush=True)
