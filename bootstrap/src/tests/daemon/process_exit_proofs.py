"""Normal foreign process termination is not an abort-style leak escape."""
import json
import pathlib
import subprocess
import sys
import tempfile

compiler=pathlib.Path(sys.argv[1]).resolve()
provider=pathlib.Path(__file__).resolve().parents[4]/'libs/clib/main.cb'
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
  clib:
    type: interface
    entry: '''+json.dumps(provider.as_posix())+'\n'
source='''include <clib>; import <clib>;
fn main(i32 argc, char** argv) -> i32 {
    clib::exit(0);
    return 0;
}
'''
leak=source.replace('    clib::exit(0);','''    mut u08* bytes = (mut u08*)clib::malloc(1);
    if (bytes == nullptr) { return 0; }
    new u08(void) @ (bytes);
    clib::exit(0);''')
released=leak.replace('    clib::exit(0);','    discard $*bytes;\n    clib::free(bytes);\n    clib::exit(0);')
automatic=source.replace('fn main','class sample { public: fn sample() {} fn ~sample() {} };\nfn main').replace('    clib::exit(0);','    sample value;\n    clib::exit(0);')
discarded=automatic.replace('    clib::exit(0);','    discard $value;\n    clib::exit(0);')
partial=source.replace('    clib::exit(0);','''    mut u08* bytes = (mut u08*)clib::malloc(2);
    if (bytes == nullptr) { return 0; }
    new u08(void) @ (bytes);
    *bytes = 7;
    discard $*bytes;
    clib::free(bytes);
    clib::exit(0);''')
partial_stale=partial.replace('    clib::free(bytes);','    u08 stale = *bytes;\n    clib::free(bytes);')
partial_double=partial.replace('    *bytes = 7;','    new u08(void) @ (bytes);\n    *bytes = 7;')
for name,code,failure in [('normal_exit',source,None),('normal_exit_with_storage',leak,'construction obligation'),('normal_exit_after_release',released,None),
                          ('normal_exit_with_automatic_object',automatic,'construction obligation'),('normal_exit_after_discard',discarded,None),
                          ('partial_byte_lifetime',partial,None),('partial_stale_byte',partial_stale,'invalidated lifetime'),
                          ('partial_double_construction',partial_double,'placement overlaps')]:
    with tempfile.TemporaryDirectory(prefix=name) as tmp:
        path=pathlib.Path(tmp)
        (path/'main.cb').write_text(code)
        (path/'cinnabar.yaml').write_text(manifest)
        result=subprocess.run([str(compiler),'--batch','build',str(path/'cinnabar.yaml'),'app'],
                              stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
        if failure:
            assert result.returncode!=0 and failure in result.stdout,(name,result.stdout)
        else:
            assert result.returncode==0,(name,result.stdout)
            artifact=path/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
            assert subprocess.run([str(artifact)],timeout=10).returncode==0
        print(name,'PASS',flush=True)
