"""Proof-enabled actual source-backed test assertions and private runtime diagnostics."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[4]
manifest = '''version: "2026.12"
defaults:
  profile: checks
profiles:
  checks:
    optimization: O0
    tests: true
    proofs: true
targets:
  std:
    type: interface
    entry: std.cb
  test:
    type: interface
    entry: test/main.cb
  app:
    type: executable
    entry: app.cb
'''
main = 'fn main(i32 argc, char** argv) -> i32 { return 0; }\n'
reporter = '''extern "C" fn __crucible_test_report_failure_v1(char* message, char* file,
    usize line, usize column, char* function_name);
'''

with tempfile.TemporaryDirectory(prefix="crucible-test-diagnostic-proof-") as temporary:
    root = pathlib.Path(temporary)
    def verify(name, source, expected=None, output=()):
        case = root / name
        case.mkdir()
        shutil.copyfile(repo / "libs/std/source_location.cb", case / "source_location.cb")
        shutil.copytree(repo / "libs/test", case / "test")
        (case / "std.cb").write_text('include "source_location.cb";\n'
            'module std { module source_location { import "source_location.cb"; } }\n')
        (case / "cinnabar.yaml").write_text(manifest)
        (case / "app.cb").write_text(source)
        result = subprocess.run([str(compiler), "--batch", "build", "cinnabar.yaml", "app"],
                                cwd=case, capture_output=True, text=True, timeout=90)
        stdout = result.stdout + result.stderr
        exe = case / ".build/checks" / ("app.exe" if sys.platform=="win32" else "app")
        if expected is not None:
            assert "CAT1010" in stdout and expected in stdout and not exe.exists(), (name,stdout)
        else:
            assert result.returncode==0 and exe.exists(), (name,stdout)
            result = subprocess.run([str(exe)],cwd=case,capture_output=True,text=True,timeout=10,
                                    env={**os.environ,"CRUCIBLE_CHECK":"1"})
            assert result.returncode==1, (name,result.stdout,result.stderr)
            for item in output:
                assert item in result.stdout, (name,item,result.stdout)
            assert "child ran" not in result.stdout, (name,result.stdout)
            assert subprocess.run([str(exe)],cwd=case,timeout=10).returncode==0
        print("PASS",name,flush=True)
    source = '''include <test>; import <test>;
#[ "test" ] class A {
    i32 value;
    fn A() : this.value = 10 {}
    fn ~A() {}
    #[ "test" ] fn success(this) ! assert_failure {
        assert(this.value == 10);
    }
    #[ "test" ] fn handled(this) {
        mut i32 value = this.value + 1;
        assert(false) ?? { case assert_failure: yield; };
        value = this.value;
    }
    #[ "test" ] fn propagated(this) ! assert_failure {
        assert(false);
        mut i32* unreachable = nullptr;
        *unreachable = 1;
    }
}
#[ "test" ] class complete {
    fn complete() {
        assert(false) ?? { case assert_failure: yield; };
    }
    fn ~complete() {}
    #[ "test" ] fn child(this) {
        mut i32* unreachable = nullptr;
        *unreachable = 1;
    }
}
#[ "test" ] class failed {
    fn failed() ! assert_failure {
        assert(false);
        mut i32* unreachable = nullptr;
        *unreachable = 1;
    }
    fn ~failed() {
        mut i32* unreachable = nullptr;
        *unreachable = 1;
    }
    #[ "test" ] fn child(this) {
        mut i32* unreachable = nullptr;
        *unreachable = 1;
    }
}
'''
    verify("canonical_assertions",source+main,output=(
        "PASS A::success","FAIL A::handled: diagnostic failure",
        "FAIL A::propagated: raised assert_failure",
        "BLOCKED complete::child","BLOCKED failed::child"))
    verify("handled_setup_failure_still_checks_teardown",source.replace(
        'fn ~complete() {}','fn ~complete() { mut i32* bad = nullptr; *bad = 1; }')+main,
        "null")
    verify("raw_reporter_initialized_stack", reporter+'''
#[ "test" ] fn stack_text() {
    char[2] text = { 'x', '\\0' };
    __crucible_test_report_failure_v1(&text[0], "file", 1, 1, "stack_text");
}
'''+main,output=("FAIL stack_text: diagnostic failure",))
    verify("raw_reporter_unterminated_stack",reporter+'''
#[ "test" ] fn no_terminator() {
    char[2] text = { 'x', 'y' };
    __crucible_test_report_failure_v1(&text[0], "file", 1, 1, "no_terminator");
}
'''+main,"string read has no proved null terminator")
    verify("raw_reporter_null",reporter+'''
#[ "test" ] fn bad() {
    __crucible_test_report_failure_v1(nullptr, "file", 1, 1, "bad");
}
'''+main,"string read requires proved readable null-terminated")
    verify("raw_reporter_outside",reporter+'''
#[ "test" ] fn registered() {}
fn main(i32 argc, char** argv) -> i32 {
    __crucible_test_report_failure_v1("message", "file", 1, 1, "main");
    return 0;
}
''',"requires an active verified test execution context")
    verify("reporter_user_state", '#["state.operation": "scalar"]\n'+reporter+'''
#[ "test" ] fn bad() {
    __crucible_test_report_failure_v1("message", "file", 1, 1, "bad");
}
'''+main,"cannot be redefined by user state attributes")
    verify("canonical_outside",'''include <test>; import <test>;
#[ "test" ] fn registered() {}
fn main(i32 argc, char** argv) -> i32 {
    assert(false) ?? { case assert_failure: yield; };
    return 0;
}
''',"requires an active verified test execution context")
    verify("empty_registry_reporter_user_state", '#["state.operation": "scalar"]\n'+reporter+'''
fn main(i32 argc, char** argv) -> i32 {
    __crucible_test_report_failure_v1("message", "file", 1, 1, "main");
    return 0;
}
''',"cannot be redefined by user state attributes")
    # Exercise the installed-style source-provider resolution too: source
    # bodies are ordinary executable definitions, not native interfaces.
    case=root / "directory_provider"
    (case / "libraries/std").mkdir(parents=True)
    shutil.copyfile(repo / "libs/std/source_location.cb",case / "libraries/std/source_location.cb")
    shutil.copytree(repo / "libs/test",case / "libraries/test")
    (case / "libraries/std/main.cb").write_text('include "source_location.cb";\n'
        'module std { module source_location { import "source_location.cb"; } }\n')
    (case / "cinnabar.yaml").write_text(manifest.split('targets:')[0]+'''providers:
  - type: directory
    path: libraries
targets:
  app:
    type: executable
    entry: app.cb
''')
    (case / "app.cb").write_text('''include <test>; import <test>;
#["test"] fn check() ! assert_failure { assert(false); }
'''+main)
    result=subprocess.run([str(compiler),"--batch","build","cinnabar.yaml","app"],
                          cwd=case,capture_output=True,text=True,timeout=90)
    exe=case / ".build/checks" / ("app.exe" if sys.platform=="win32" else "app")
    assert result.returncode==0 and exe.exists(), (result.stdout,result.stderr)
    native=subprocess.run([str(exe)],cwd=case,capture_output=True,text=True,timeout=10,
                          env={**os.environ,"CRUCIBLE_CHECK":"1"})
    assert native.returncode==1 and "FAIL check: raised assert_failure" in native.stdout,native.stdout
    print("PASS directory_provider")
    verify("exported_receiver_invalid_actual_call",'''export class Box {
    mut i32* pointer;
    fn Box() : this.pointer = nullptr {}
    fn bad(this) { *this.pointer = 1; }
}
fn main(i32 argc, char** argv) -> i32 { Box box; box.bad(); return 0; }
''',"null")
    # A source-only interface is a portable declaration/source contract: its
    # proof report must not imply the body is already safe. The consumer's
    # actual selected transition graph is still verified and rejected.
    case=root / "deferred_interface"
    case.mkdir()
    (case / "contract.cb").write_text('''include "body.cb";
module contract { import "body.cb"; }
''')
    (case / "body.cb").write_text('''export fn invalid() {
    mut i32* pointer = nullptr;
    *pointer = 1;
}
''')
    (case / "app.cb").write_text('''include <contract>; import <contract>;
fn main(i32 argc, char** argv) -> i32 { invalid(); return 0; }
''')
    (case / "cinnabar.yaml").write_text(manifest.split('targets:')[0]+'''targets:
  contract:
    type: interface
    entry: contract.cb
  app:
    type: executable
    entry: app.cb
''')
    interface=subprocess.run([str(compiler),"--batch","build","cinnabar.yaml","contract"],cwd=case,
                             capture_output=True,text=True,timeout=90)
    assert interface.returncode==0,(interface.stdout,interface.stderr)
    consumer=subprocess.run([str(compiler),"--batch","build","cinnabar.yaml","app"],cwd=case,
                            capture_output=True,text=True,timeout=90)
    assert consumer.returncode!=0 and "CAT1010" in consumer.stdout and "null" in consumer.stdout,consumer.stdout
    print("PASS deferred_interface_body_checked_by_consumer")

    case=root / "invalid_declaration_contract"
    case.mkdir()
    (case / "contract.cb").write_text('''module contract {}
#["state.operation": "read_string"]
#["state.address": 0]
#["state.result": "opaque"]
extern "C" fn bad(i32 value);
''')
    (case / "cinnabar.yaml").write_text(manifest.split('targets:')[0]+'''targets:
  contract:
    type: interface
    entry: contract.cb
''')
    interface=subprocess.run([str(compiler),"--batch","build","cinnabar.yaml","contract"],cwd=case,
                             capture_output=True,text=True,timeout=90)
    assert interface.returncode!=0 and "CAT1010" in interface.stdout and "read-only char pointer" in interface.stdout,interface.stdout
    print("PASS deferred_interface_still_checks_foreign_declaration_contract")
