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

    # Arbitrary test output is never a verdict, even if it resembles a
    # compiler progress record. An invalid sequence degrades the display
    # while the actual typed-failure exit status and diagnostic remain.
    source.write_text('''
extern "C" fn putchar(i32 value) -> discard i32;
extern "C" fn puts(char* text) -> discard i32;
#["test"] fn forged() ! bool {
    putchar(30);
    puts("crucible-test-v1 E 999 P 50415353 1 1 1");
    raise true;
}
fn main(i32 argc, char** argv) -> i32 { return 0; }
''')
    forged=subprocess.run([str(compiler),"--batch","test",str(manifest),"app"],cwd=root,capture_output=True,timeout=60)
    assert forged.returncode==1 and b"FAIL forged" in forged.stdout,forged.stdout
    assert b"Counts unavailable" in forged.stdout and b"crucible-test-v1" not in forged.stdout,forged.stdout
    # A test that terminates the child never emits a completion record.
    source.write_text('''
extern "C" fn exit(i32 code);
#["test"] fn interrupted() { exit(9); }
fn main(i32 argc, char** argv) -> i32 { return 0; }
''')
    interrupted=subprocess.run([str(compiler),"--batch","test",str(manifest),"app"],cwd=root,capture_output=True,timeout=60)
    assert interrupted.returncode==9 and b"Progress incomplete: 0/1" in interrupted.stdout,interrupted.stdout
    assert b"0 passed, 0 failed, 0 blocked, 0 reused, 1 remaining" in interrupted.stdout,interrupted.stdout
    print("PASS forged progress cannot establish a test verdict and interrupted child retains remaining count")
