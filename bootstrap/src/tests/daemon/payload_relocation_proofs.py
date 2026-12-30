"""Relocation transfers dispatch-owned values and invalidates their old aliases."""
import hashlib
import pathlib
import subprocess
import sys
import tempfile

compiler=pathlib.Path(sys.argv[1]).resolve()
manifest='''version: "2026.12"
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
header='''class failure {
  public:
    fn failure(i32 code) : this.code = code {}
    i32 code;
};
'''
ordinary=header+'''fn choose() -> i32 | failure { return failure(7); }
fn forward() ! failure {
    choose() ?? {
        case i32 value: return;
        case failure problem: raise $problem;
    };
}
fn main(i32 argc, char** argv) -> i32 {
    forward() ?? { case failure problem: return problem.code - 7; };
    return 1;
}
'''
raised=header+'''fn first() ! failure { raise failure(7); }
fn forward() ! failure {
    first() ?? { case failure problem: raise $problem; };
}
fn main(i32 argc, char** argv) -> i32 {
    forward() ?? { case failure problem: return problem.code - 7; };
    return 1;
}
'''
scalar='''fn choose() -> i32 | bool { return 7; }
fn main(i32 argc, char** argv) -> i32 {
    choose() ?? {
        case i32 value:
            i32 moved = $value;
            return moved - 7;
        case bool: return 1;
    };
    return 1;
}
'''
stale=scalar.replace('i32 moved = $value;', 'i32* alias = &value; i32 moved = $value;').replace('return moved - 7;', 'return *alias - moved;')
cases=[('ordinary_record_payload',ordinary,None),('raised_owned_payload',raised,None),
       ('ordinary_scalar_payload',scalar,None),('stale_payload_alias',stale,'invalidated lifetime')]
for name,source,diagnostic in cases:
    with tempfile.TemporaryDirectory(prefix='payload-relocation-'+name) as tmp:
        path=pathlib.Path(tmp);config=path/'cinnabar.yaml'
        config.write_text(manifest);(path/'main.cb').write_text(source)
        command=[str(compiler),'--batch','build',str(config),'app']
        result=subprocess.run(command,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        binary=path/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
        if diagnostic:
            assert result.returncode!=0 and 'CAT1010' in result.stdout and diagnostic in result.stdout,(name,result.stdout)
            assert not binary.exists()
        else:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(binary)],timeout=10).returncode==0
            before=hashlib.sha256(binary.read_bytes()).digest()
            config.write_text(manifest.replace('proofs: true','proofs: false'))
            result=subprocess.run(command,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
            assert result.returncode==0,(name,result.stdout)
            assert hashlib.sha256(binary.read_bytes()).digest()==before,'proof metadata changed native output'
        print(name,'PASS',flush=True)
