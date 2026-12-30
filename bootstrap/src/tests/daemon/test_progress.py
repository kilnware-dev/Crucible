"""Use the real CLI and native runner to observe live counts, hierarchy and elapsed time."""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[4]/"tests"))
from shell_runner import Shell

compiler=pathlib.Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory(prefix="native-test-progress-") as directory:
    root=pathlib.Path(directory)
    manifest=root/"cinnabar.yaml"
    manifest.write_text('''version: "2026.12"
defaults:
  profile: checks
profiles:
  checks:
    optimization: O0
    proofs: false
    tests: true
targets:
  app:
    type: executable
    entry: main.cb
''')
    source=root/"main.cb"
    wait_declaration = 'extern "C" fn Sleep(u32 milliseconds);' if os.name=="nt" else 'extern "C" fn usleep(u32 microseconds) -> discard i32;'
    wait_call = 'Sleep(350);' if os.name=="nt" else 'usleep(350000);'
    source.write_text(wait_declaration+'''
extern "C" fn puts(char* text) -> discard i32;
#["test": "group::label"] class A {
    fn A() {}
    fn ~A() {}
    #["test": "nested::label"] class B {
        fn B(A& enclosing) {}
        fn ~B() {}
        #["test": "slow::leaf"] fn a(this) { WAIT_CALL }
        #["test": "fails"] fn b(this) ! bool { raise true; }
    }
    #["test": "following"] fn c(this) { puts("after failure"); }
}
#["test": "outside"] fn outside() {}
fn main(i32 argc, char** argv) -> i32 { return 0; }
'''.replace("WAIT_CALL",wait_call))
    with Shell([str(compiler),"--plain","--no-lsp",str(manifest)],root,timeout=60) as shell:
        shell.wait_for(lambda data:b"[app] Build succeeded" in data)
        start=len(shell.output())
        shell.send("test app")
        live=shell.wait_for(lambda data:b"RUN group::label::nested::label::slow::leaf" in data,start)
        assert b"PASS group::label::nested::label::slow::leaf" not in live,live
        complete=shell.wait_for(lambda data:b"[crucible] Test failed" in data,start).decode("utf-8")
        assert "4 registered tests" in complete,complete
        for line in ("group::label","nested::label","PASS group::label::nested::label::slow::leaf",
                     "FAIL group::label::nested::label::fails","PASS group::label::following"):
            assert line in complete,complete
        assert re.search(r"[├└]── group::label\r?\n",complete),complete
        assert re.search(r"[│ ] +[├└]── nested::label\r?\n",complete),complete
        match=re.search(r"PASS group::label::nested::label::slow::leaf \(([0-9.]+) (ms|s)\)",complete)
        assert match and float(match[1])*(1000 if match[2]=="s" else 1)>=300,complete
        assert "3 passed, 1 failed, 0 blocked, 0 reused, 0 remaining" in complete,complete
        assert "\x1e" not in complete and "crucible-test-v1" not in complete,complete
    batch=subprocess.run([str(compiler),"--batch","test",str(manifest),"app"],cwd=root,capture_output=True,timeout=60)
    output=batch.stdout.decode("utf-8")
    assert batch.returncode==1 and "3 passed, 1 failed, 0 blocked, 0 reused, 0 remaining" in output,output
    assert "└──" in output and "crucible-test-v1" not in output,output
    artifact=root/".build/checks"/("app.exe" if os.name=="nt" else "app")
    direct=subprocess.run([str(artifact)],cwd=root,env={**os.environ,"CRUCIBLE_CHECK":"1"},capture_output=True,timeout=20)
    assert direct.returncode==1 and b"PASS group::label::nested::label::slow::leaf" in direct.stdout,direct
    assert b"crucible-test-v1" not in direct.stdout,direct.stdout
    print("PASS live native test progress, real monotonic timing, typed failure continuation, metadata tree and legacy direct run")
