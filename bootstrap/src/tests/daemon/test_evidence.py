"""Exact resident test closure evidence changes only for transitive users."""
import json
import os
import subprocess
import pathlib
import sys
import tempfile

sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[4]/"tests"))
from shell_runner import Shell
compiler=pathlib.Path(sys.argv[1]).resolve()

# The positive selective-verdict fixture requires an eligible native
# execution context. A test launcher may itself need loader overrides
# (e.g. CTest distributed with a private toolchain); those overrides
# intentionally disable reuse when inherited by Crucible. Give this
# isolated compiler/child process tree a controlled loader environment,
# without modifying the test launcher's environment or production policy.
selective_environment={
    key:value for key,value in os.environ.items()
    if not (key.upper()=="__COMPAT_LAYER" if sys.platform=="win32" else
            key.startswith(("LD_","DYLD_")) or key=="GLIBC_TUNABLES")
}

with tempfile.TemporaryDirectory(prefix="test-evidence-") as directory:
    root=pathlib.Path(directory)
    source=root/"main.cb"
    manifest=root/"cinnabar.yaml"
    manifest.write_text("""version: "2026.12"
defaults:
  profile: checks
profiles:
  checks:
    optimization: O0
    proofs: true
    tests: true
targets:
  app:
    type: executable
    entry: main.cb
""")
    text='''fn shared_value() -> i32 { return 7; }
fn transitive() -> i32 { return shared_value(); }
fn other() -> i32 { return 4; }
#["test"] fn a() -> void { discard transitive(); }
#["test"] fn b() -> void { discard shared_value(); }
#["test"] fn c() -> void { discard other(); }
fn main(i32 argc, char** argv) -> i32 { return 0; }
'''
    source.write_text(text)
    with Shell([str(compiler),"--plain","--no-lsp","--incremental-native",str(manifest)],root,timeout=60,env=selective_environment) as shell:
        shell.wait_for(lambda data:b"[app] Build succeeded" in data)
        def evidence():
            report=shell.command("test-evidence app").decode(errors="replace")
            data=next(json.loads(line) for line in report.splitlines() if line.startswith("{") and '"tests"' in line)
            assert data["evidenceAvailable"],data
            return data
        original=evidence()
        assert original["selectiveRunner"] and original["runtimeVerdict"]=="not-run",original
        first={test["name"]:test for test in original["tests"]}
        # Static check on an already published generation must not run tests
        # or replace the executable, and Run still launches the same artifact.
        artifact=root/".build/checks"/("app.exe" if sys.platform=="win32" else "app")
        initial_bytes=artifact.read_bytes()
        initial_stats=shell.command("stats app")
        semantic=shell.command("check app")
        assert b"Check succeeded" in semantic and b"PASS " not in semantic and b"Process exited with code" not in semantic,semantic
        after_check=shell.command("stats app")
        import re
        for counter in (b"artifact_requests",b"validation_count"):
            pattern=counter+rb"=(\d+)"
            assert re.search(pattern,initial_stats).group(1)==re.search(pattern,after_check).group(1),(initial_stats,after_check)
        assert artifact.read_bytes()==initial_bytes and evidence()["runtimeVerdict"]=="not-run"
        application=shell.command("run --inline app")
        assert b"Process exited with code 0" in application and b"PASS " not in application,application
        assert set(first)=={"a","b","c"},first
        assert all(test["reusable"] for test in first.values()),first
        assert any("shared_value(" in name for name in first["a"]["dependencies"]),first
        assert any("transitive(" in name for name in first["a"]["dependencies"]),first
        completed=shell.command("test app")
        assert all(f"PASS {name}".encode() in completed for name in ("a","b","c")),completed
        assert b"[crucible] Test passed" in completed and b"REUSED " not in completed,completed
        assert b"3 passed, 0 failed, 0 blocked, 0 reused, 0 remaining" in completed,completed
        report=evidence()
        assert report["runtimeVerdict"]=="passed" and report.get("executed")==3 and report["reused"]==0,(completed,report)
        repeated=shell.command("test app")
        assert all(f"REUSED {name}".encode() in repeated for name in ("a","b","c")),repeated
        assert b"PASS " not in repeated and b"Test passed" in repeated,repeated
        assert b"0 passed, 0 failed, 0 blocked, 3 reused, 0 remaining" in repeated,repeated
        assert b"reuse candidate)" not in repeated and b"crucible-test-v1" not in repeated,repeated
        # Run is an explicit application/test launch, not selective check.
        full=shell.command("run --tests app")
        assert all(f"PASS {name}".encode() in full for name in ("a","b","c")) and b"REUSED " not in full,full
        start=len(shell.output())
        source.write_text(text.replace("return 7;","return 8;"))
        shell.wait_for(lambda data:b"[app] Build succeeded" in data,start=start)
        changed=evidence()
        assert changed["runtimeVerdict"]=="not-run",changed
        second={test["name"]:test for test in changed["tests"]}
        for test in first:
            assert first[test]["identity"]==second[test]["identity"],(first,second)
            assert (first[test]["dependencyDigest"]!=second[test]["dependencyDigest"])==(test in {"a","b"}),(first,second)
        print("PASS transitive test dependency digests change only for users; unrelated c retains identity and evidence",flush=True)

        selective=shell.command("test app")
        assert b"PASS a" in selective and b"PASS b" in selective and b"REUSED c" in selective,selective
        assert b"PASS c" not in selective and b"Test passed" in selective,selective
        assert b"2 passed, 0 failed, 0 blocked, 1 reused, 0 remaining" in selective,selective
        report=evidence()
        assert report["runtimeVerdict"]=="passed" and report.get("executed")==2 and report["reused"]==1,(selective,report)
        print("PASS exact resident selection reruns only transitive users",flush=True)

        # The private generated runner accepts only exact selection bits,
        # not arbitrary output from user functions.
        artifact=root/".build/checks"/("app.exe" if sys.platform=="win32" else "app")
        for selector, code in (("S000",73),("S101",73),("S00",2),("S0000",2),("S0x0",2),("1",0)):
            receipt=root/("receipt-"+selector)
            outcome=subprocess.run([str(artifact)],env={**selective_environment,"CRUCIBLE_CHECK":selector,
                "CRUCIBLE_CHECK_RECEIPT":str(receipt)},capture_output=True,text=True,timeout=10)
            assert outcome.returncode==code,(selector,outcome.returncode,outcome.stdout,outcome.stderr)
            if code==73:
                assert receipt.read_bytes()==b"cinnabar-selective-v1\n"+selector[1:].encode()+b"\ncomplete\n",selector
            else:
                assert not receipt.exists(),selector
            if selector=="S101":
                assert "PASS a" in outcome.stdout and "PASS c" in outcome.stdout and "PASS b" not in outcome.stdout,outcome.stdout
            if code==2: assert "PASS " not in outcome.stdout,outcome.stdout
        no_receipt=subprocess.run([str(artifact)],env={**selective_environment,"CRUCIBLE_CHECK":"S000"},capture_output=True,timeout=10)
        assert no_receipt.returncode==2,no_receipt
        existing=root/"existing-receipt"
        existing.write_bytes(b"untouched")
        rejected=subprocess.run([str(artifact)],env={**selective_environment,"CRUCIBLE_CHECK":"S000",
            "CRUCIBLE_CHECK_RECEIPT":str(existing)},capture_output=True,timeout=10)
        assert rejected.returncode==2 and existing.read_bytes()==b"untouched",rejected

        # No verdict survives a failed compile as the current runtime result.
        start=len(shell.output())
        source.write_text(text+"\nfn broken(")
        shell.wait_for(lambda data:b"[app] Build failed" in data,start=start)
        unavailable=shell.command("test-evidence app")
        assert b"No current compiled test evidence" in unavailable,unavailable
        # A typed runtime failure is valid code; the entire mixed test target
        # must execute and its result is red, not the cached earlier pass.
        failing=text+'\n#["test"] fn error_case() ! bool { raise true; }\n'
        start=len(shell.output())
        source.write_text(failing)
        shell.wait_for(lambda data:b"[app] Build succeeded" in data,start=start)
        mixed=evidence()
        assert not mixed["selectiveRunner"] and mixed["runtimeVerdict"]=="not-run",mixed
        failed=shell.command("test app")
        assert b"FAIL error_case" in failed and b"Test failed" in failed and b"REUSED " not in failed,failed
        assert all(f"PASS {name}".encode() in failed for name in ("a","b","c")),failed
        report=evidence()
        assert report["runtimeVerdict"]=="failed" and report["reused"]==0,report
        # Reverting publishes another generation. It has no current runtime
        # verdict until checked, and no reuse across the mixed opaque run.
        start=len(shell.output())
        source.write_text(text)
        shell.wait_for(lambda data:b"[app] Build succeeded" in data,start=start)
        assert evidence()["runtimeVerdict"]=="not-run"
        recovered=shell.command("test app")
        assert b"Test passed" in recovered and b"REUSED " not in recovered,recovered
        assert evidence()["runtimeVerdict"]=="passed"
        print("PASS malformed selection, build failure, runtime failure, and recovery cannot forge or reuse a stale verdict",flush=True)


# An unsupported compatibility or loader configuration must fall back to
# ordinary checks, never report unknown test-by-test counts or cached passes.
# The harmless test environment override is private to this process tree.
with tempfile.TemporaryDirectory(prefix="test-evidence-context-") as directory:
    root=pathlib.Path(directory)
    source=root/"main.cb"
    manifest=root/"cinnabar.yaml"
    manifest.write_text("""version: "2026.12"
defaults:
  profile: checks
profiles:
  checks:
    optimization: O0
    proofs: true
    tests: true
targets:
  app:
    type: executable
    entry: main.cb
""")
    source.write_text(text)
    environment={**selective_environment}
    if sys.platform=="win32":
        environment["__COMPAT_LAYER"]="CrucibleUnsupportedTestLayer"
    else:
        environment["LD_LIBRARY_PATH"]=""
    with Shell([str(compiler),"--plain","--no-lsp","--incremental-native",str(manifest)],root,timeout=60,env=environment) as shell:
        shell.wait_for(lambda data:b"[app] Build succeeded" in data)
        for _ in range(2):
            checked=shell.command("test app")
            assert b"running all tests without verdict reuse" in checked,checked
            assert b"Test passed" in checked and b"REUSED " not in checked,checked
            assert all(f"PASS {name}".encode() in checked for name in ("a","b","c")),checked
        report=shell.command("test-evidence app").decode(errors="replace")
        result=next(json.loads(line) for line in report.splitlines() if line.startswith("{") and '"tests"' in line)
        assert result["runtimeVerdict"]=="passed" and result["reused"]==0 and "executed" not in result,result
    print("PASS unsupported runtime environment safely runs all tests with an explanatory diagnostic",flush=True)

# One-shot check is static even when runtime cases are enabled and will fail at
# execution. Batch test and interactive test share the native launch convention.
with tempfile.TemporaryDirectory(prefix="check-test-separation-") as directory:
    root=pathlib.Path(directory)
    manifest=root/"cinnabar.yaml"
    manifest.write_text("""version: "2026.12"
defaults:
  profile: checks
profiles:
  checks:
    optimization: O0
    tests: true
targets:
  app:
    type: executable
    entry: main.cb
""")
    (root/"main.cb").write_text('''#["test"] fn failure() ! bool { raise true; }
fn main(i32 argc, char** argv) -> i32 { return 7; }
''')
    binary=root/".build/checks"/("app.exe" if sys.platform=="win32" else "app")
    def batch(operation):
        return subprocess.run([str(compiler),"--batch",operation,str(manifest),"app"],cwd=root,
                              capture_output=True,text=True,timeout=60)
    checked=batch("check")
    assert checked.returncode==0 and "FAIL failure" not in checked.stdout and not binary.exists(),checked
    tested=batch("test")
    assert tested.returncode==1 and "FAIL failure" in tested.stdout and "Test failed" in tested.stdout,tested
    assert binary.is_file()
    before=binary.read_bytes()
    checked=batch("check")
    assert checked.returncode==0 and "FAIL failure" not in checked.stdout and binary.read_bytes()==before,checked
    print("PASS one-shot check is non-emitting and does not execute runtime tests; batch test executes the exact target",flush=True)

# Static/shared test commands execute their native dispatcher only on test;
# semantic batch checking the same registered cases creates no archive or DLL.
with tempfile.TemporaryDirectory(prefix="check-test-library-batch-") as directory:
    root=pathlib.Path(directory)
    manifest=root/"cinnabar.yaml"
    manifest.write_text("""version: "2026.12"
profiles:
  debug:
    optimization: O0
    tests: true
targets:
  stat:
    type: static
    entry: stat.cb
  dynamic_lib:
    type: shared
    entry: dynamic.cb
""")
    for target,source in (("stat","stat.cb"),("dynamic_lib","dynamic.cb")):
        (root/source).write_text('#["test"] fn passes() {}\n#["test"] fn fails() ! bool { raise true; }\n')
        check=subprocess.run([str(compiler),"--batch","check",str(manifest),target],cwd=root,
                             capture_output=True,text=True,timeout=60)
        assert check.returncode==0 and "PASS passes" not in check.stdout and not list((root/".build/debug").glob(target+"*")),check
        test=subprocess.run([str(compiler),"--batch","test",str(manifest),target],cwd=root,
                            capture_output=True,text=True,timeout=60)
        assert test.returncode==1 and "PASS passes" in test.stdout and "FAIL fails" in test.stdout and "Test failed" in test.stdout,test
    print("PASS static/shared checks do not emit native artifacts, followed by exact batch runtime tests",flush=True)

# A clean source-backed dependency is validated without compiling or
# publishing its archive, and a dependency edit cannot reuse stale semantics.
with tempfile.TemporaryDirectory(prefix="source-static-check-") as directory:
    root = pathlib.Path(directory)
    manifest = root / "cinnabar.yaml"
    manifest.write_text('version: "2026.12"\ndefault_target: app\ntargets:\n  support:\n    type: static\n    entry: support.cb\n  app:\n    entry: app.cb\n')
    support = root / "support.cb"
    support.write_text('module support { export fn value() -> i32 { return 7; } }')
    (root / "app.cb").write_text('include <support>; import <support>; fn main(i32 argc, char** argv) -> i32 { return value(); }')
    command = [str(compiler), "--batch", "check", str(manifest), "app"]
    outcome = subprocess.run(command, cwd=root, capture_output=True, timeout=30)
    assert outcome.returncode == 0 and b"Check succeeded" in outcome.stdout, outcome
    assert not (root / ".build").exists() or not any(p.is_file() for p in (root / ".build").rglob("*")), outcome
    support.write_text('module support { export fn value() -> i32 { return missing; } }')
    outcome = subprocess.run(command, cwd=root, capture_output=True, timeout=30)
    assert outcome.returncode != 0 and b"missing" in outcome.stdout, outcome
    assert not (root / ".build").exists() or not any(p.is_file() for p in (root / ".build").rglob("*")), outcome
    print("PASS clean source-backed dependency checks validate inputs and emit no native files", flush=True)
