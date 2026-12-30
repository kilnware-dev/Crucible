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

# A full source provider already declares the platform's monotonic clock.
# In particular, WinAPI uses the system calling convention, a BOOL enum
# result and mutable pointers, unlike the runner's ordinary CRT functions.
# Linux's provider has a named timespec record. Generated bindings must
# share these native symbols with their ABI-compatible declarations.
with tempfile.TemporaryDirectory(prefix="native-test-provider-clock-") as directory:
    root=pathlib.Path(directory)
    provider=pathlib.Path(__file__).resolve().parents[4]/"libs"
    manifest=root/"cinnabar.yaml"
    manifest.write_text('''version: "2026.12"
defaults:
  profile: checks
  platform: host
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
  linux:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux
profiles:
  checks:
    optimization: O0
    proofs: false
    tests: true
providers:
  - type: directory
    path: "PROVIDER"
targets:
  app:
    type: executable
    entry: main.cb
'''.replace("PROVIDER",provider.as_posix()))
    (root/"main.cb").write_text('''
include <std>;
import <std::chrono>;
#["test"] fn provider_clock() ! bool {
    std::timepoint first = std::monotonic_now();
    std::timepoint last = std::monotonic_now();
    std::timespan interval(first, last);
    std::duration elapsed = interval.elapsed();
    if (elapsed.nanoseconds() < 0) { raise true; }
}
fn main(i32 argc, char** argv) -> i32 { return 0; }
''')
    native=subprocess.run([str(compiler),"--batch","test",str(manifest),"app"],cwd=root,capture_output=True,timeout=90)
    assert native.returncode==0 and b"1 passed, 0 failed, 0 blocked, 0 reused, 0 remaining" in native.stdout,(native.stdout,native.stderr)
    assert re.search(rb"PASS provider_clock \([0-9.]+ (ns|us|ms|s)\)",native.stdout),(native.stdout,native.stderr)
    print("PASS generated native timing shares the actual source provider's platform clock ABI")

    # The backend may coalesce only ABI-compatible native declarations.
    # An incompatible result type must still fail closed before execution.
    if os.name=="nt":
        incompatible='''extern "system" fn QueryPerformanceCounter(mut i64* result) -> i64;
#["test"] fn incompatible() { i64 value; discard QueryPerformanceCounter(&value); }
'''
        clock_symbol=b"QueryPerformanceCounter"
    else:
        incompatible='''extern "C" fn clock_gettime(i32 id, mut i64* result) -> i64;
#["test"] fn incompatible() { i64 value; discard clock_gettime(1, &value); }
'''
        clock_symbol=b"clock_gettime"
    (root/"main.cb").write_text(incompatible+"fn main(i32 argc, char** argv) -> i32 { return 0; }\n")
    rejected=subprocess.run([str(compiler),"--batch","build",str(manifest),"app"],cwd=root,capture_output=True,timeout=90)
    diagnostics=rejected.stdout+rejected.stderr
    assert rejected.returncode!=0 and b"duplicate native function symbol" in diagnostics and clock_symbol in diagnostics,diagnostics
    print("PASS incompatible native clock ABI remains a build error")
