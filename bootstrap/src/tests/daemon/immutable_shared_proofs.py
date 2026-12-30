"""Pure immutable primitive shared storage is established once without a lazy mutable guard."""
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
definition='''fn empty() -> char* {
    shared const char zero;
    return &zero;
}
'''
main='''fn main(i32 argc, char** argv) -> i32 {
    char* first = empty();
    char* second = empty();
    if (first != second) { return 1; }
    return (i32)*first;
}
'''
bad=main.replace('    return (i32)*first;','    mut char* writable = (mut char*)first;\n    *writable = (char)1;\n    return 0;')
for name,source,static,negative in [
    ('stable_shared_identity',definition+main,False,False),
    ('immutable_shared_write',definition+bad,False,True),
    ('static_library_shared_value','export '+definition,True,False),
]:
    with tempfile.TemporaryDirectory(prefix=name) as tmp:
        path=pathlib.Path(tmp);config=path/'cinnabar.yaml'
        config.write_text(manifest.replace('type: executable','type: static') if static else manifest)
        if static:
            (path/'main.cb').write_text('module app { include "api.cb"; import "api.cb"; }')
            (path/'api.cb').write_text(source)
        else:
            (path/'main.cb').write_text(source)
        command=[str(compiler),'--batch','build',str(config),'app']
        result=subprocess.run(command,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        binary=path/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
        if negative:
            assert result.returncode!=0 and ('writable storage' in result.stdout or 'mutable' in result.stdout),(name,result.stdout)
            assert not binary.exists()
        else:
            assert result.returncode==0,(name,result.stdout)
            if not static:
                assert subprocess.run([str(binary)],timeout=10).returncode==0
                before=hashlib.sha256(binary.read_bytes()).digest()
                config.write_text(manifest.replace('proofs: true','proofs: false'))
                result=subprocess.run(command,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
                assert result.returncode==0,(name,result.stdout)
                assert hashlib.sha256(binary.read_bytes()).digest()==before
        print(name,'PASS',flush=True)
