"""Exercise the same-target nested test runtime through the actual workspace test command."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
fixture = pathlib.Path(__file__).resolve().parents[4] / 'tests/16_integration/native_harness'


def run(command, **kwargs):
    return subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, timeout=60, **kwargs)


with tempfile.TemporaryDirectory(prefix='native-harness-') as directory:
    root = pathlib.Path(directory)
    shutil.copytree(fixture, root, dirs_exist_ok=True)
    manifest = root / 'cinnabar.yaml'
    def build(target):
        return run([str(compiler), '--batch', 'build', str(manifest), target], cwd=root)
    def application(target, profile='checks', checks=False):
        artifact = root / '.build' / profile / (target + ('.exe' if sys.platform == 'win32' else ''))
        environment = os.environ.copy()
        environment.pop('CRUCIBLE_CHECK', None)
        if checks:
            environment['CRUCIBLE_CHECK'] = '1'
        return run([str(artifact)], cwd=root, env=environment)
    for target in ('nested', 'failure'):
        built = build(target)
        assert built.returncode == 0 and 'Build succeeded' in built.stdout, built.stdout
    normal = application('nested')
    assert normal.returncode == 0 and normal.stdout.splitlines() == ['ordinary entry'], normal.stdout
    nested = application('nested', checks=True)
    assert nested.returncode == 0 and nested.stdout.splitlines() == [
        'standalone', 'PASS standalone', 'outer setup', 'PASS graphics::prepare', 'inner setup',
        'PASS graphics::buffers::creation', 'PASS graphics::buffers::cleanup', 'inner teardown', 'outer teardown'], nested.stdout
    failed = application('failure', checks=True)
    assert failed.returncode == 1, failed.stdout
    assert 'FAIL blocked:' in failed.stdout and 'BLOCKED blocked::must not run' in failed.stdout, failed.stdout
    assert 'invalid teardown' not in failed.stdout and 'invalid child' not in failed.stdout, failed.stdout
    assert 'FAIL shared::first fails:' in failed.stdout and 'PASS shared::still runs' in failed.stdout, failed.stdout
    assert failed.stdout.count('shared setup') == failed.stdout.count('shared teardown') == 1, failed.stdout
    for target, diagnostic in [('missing_destructor', 'requires an explicit destructor'),
                               ('missing_parent_constructor', 'constructor accepting a const enclosing reference'),
                               ('invalid_name', 'expects a nonempty name string or null')]:
        rejected = build(target)
        assert 'Build failed' in rejected.stdout and diagnostic in rejected.stdout, rejected.stdout
    interactive = run([str(compiler), '--plain', '--no-lsp', str(manifest)], cwd=root,
                      input='test nested\ntest failure\nexit\n')
    assert 'Test passed' in interactive.stdout and 'Test failed' in interactive.stdout, interactive.stdout
    manifest.write_text(manifest.read_text().replace('profile: checks', 'profile: release'))
    release = build('nested')
    assert release.returncode == 0 and 'Build succeeded' in release.stdout, release.stdout
    release = application('nested', 'release', checks=True)
    assert release.returncode == 0 and release.stdout.splitlines() == ['ordinary entry'], release.stdout
    print('PASS native nested harness, constructor failure, sibling continuation, release exclusion, and CLI test')

    proof_root = root / 'proof'
    proof_root.mkdir()
    (proof_root / 'main.cb').write_text('''#["test": "A"]
class A {
    i32 value;
    fn A() : this.value = 10 {}
    fn ~A() {}
    #["test": "B"]
    class B {
        i32 value;
        fn B(A& a) : this.value = a.value {}
        fn ~B() {}
        #["test"] fn check(this) ! bool { if (this.value != 10) { raise true; } }
    }
}
fn main(i32 argc, char** argv) -> i32 { return 0; }
''')
    (proof_root / 'cinnabar.yaml').write_text('''version: "2026.12"
defaults:
  profile: checks
profiles:
  checks:
    optimization: O0
    tests: true
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
''')
    proof = run([str(compiler), '--batch', 'build', str(proof_root / 'cinnabar.yaml'), 'app'], cwd=proof_root)
    assert proof.returncode == 0 and 'Build succeeded' in proof.stdout, proof.stdout
    artifact = proof_root / '.build/checks' / ('app.exe' if sys.platform == 'win32' else 'app')
    env = os.environ.copy()
    env['CRUCIBLE_CHECK'] = '1'
    proof = run([str(artifact)], cwd=proof_root, env=env)
    assert proof.returncode == 0 and 'PASS A::B::check' in proof.stdout, proof.stdout
    print('PASS native nested harness with state proofs enabled')

    # The closed proof runner must execute the concrete private receiver paths;
    # neither declaration-only checking nor independent symbolic parameters
    # may hide an invalid operation in a registered test or teardown.
    def prove_case(name, source, failure=None, native_status=0):
        case = root / name
        case.mkdir()
        (case / 'main.cb').write_text(source)
        (case / 'cinnabar.yaml').write_text((proof_root / 'cinnabar.yaml').read_text())
        result = run([str(compiler), '--batch', 'build', str(case / 'cinnabar.yaml'), 'app'], cwd=case)
        binary = case / '.build/checks' / ('app.exe' if sys.platform == 'win32' else 'app')
        if failure is None:
            assert result.returncode == 0 and 'Build succeeded' in result.stdout, (name,result.stdout)
            native = run([str(binary)], cwd=case, env=env)
            assert native.returncode == native_status, (name,native.stdout)
        else:
            assert 'CAT1010' in result.stdout and failure in result.stdout, (name,result.stdout)
            assert not binary.exists(), name
        print('PASS', name)

    # Const harness access preserves ordinary local mutability. A mutable
    # pointee reachable through a const reference still participates in the
    # original state-restoration and lifetime proof obligations.
    simple = """#["test": "A"]
class A {
    i32 value;
    mut i32* pointer;
    fn A() : this.value = 10, this.pointer = nullptr { this.pointer = &this.value; }
    fn ~A() {}
    #["test"] fn check(this) {
        *this.pointer = 11;
        *this.pointer = 10;
        mut i32 local = this.value;
        local = 12;
    }
}
fn main(i32 argc, char** argv) -> i32 { return 0; }
"""
    prove_case('restores_exact_pointee_value', simple)
    prove_case('changes_shared_pointee_value',simple.replace('*this.pointer = 10;', '*this.pointer = 12;'),
               'restores its incoming observable state')
    null_pointer = simple.replace(' { this.pointer = &this.value; }',' {}')
    prove_case('invalid_private_test',null_pointer,'null')
    prove_case('invalid_private_teardown',null_pointer.replace(
               '*this.pointer = 11;', 'mut i32 independent = 11;').replace(
               '*this.pointer = 10;', '').replace('fn ~A() {}','fn ~A() { *this.pointer = 11; }'),
               'null')
    failed_setup = simple.replace('fn A() : this.value = 10, this.pointer = nullptr { this.pointer = &this.value; }',
                                  'fn A() ! bool { raise true; }').replace('fn ~A() {}','fn ~A() { *this.pointer = 11; }')
    prove_case('failed_setup_skips_body_and_teardown',failed_setup,native_status=1)
    owned_resource = """#["state.operation": "acquire"]
#["state.family": "heap"]
#["state.extent": 0]
#["state.failure": "null"]
#["state.writable": true]
extern "C" fn malloc(usize size) -> mut void*;
#["state.operation": "release"]
#["state.family": "heap"]
#["state.address": 0]
#["state.failure": "none"]
extern "C" fn free(mut void* pointer);
#["test": "A"]
class A {
    mut void* resource;
    fn A() ! bool {
        this.resource = malloc(4);
        if (this.resource == nullptr) { raise true; }
    }
    fn ~A() { free(this.resource); }
    #["test"] fn check(this) { free(this.resource); }
}
fn main(i32 argc, char** argv) -> i32 { return 0; }
"""
    prove_case('borrowed_resource_release',owned_resource,'ended a pre-existing object')

    nesting = (proof_root / 'main.cb').read_text()
    nesting = nesting.replace('i32 value;\n    fn A() : this.value = 10 {}',
                              'i32 value;\n    mut i32* pointer;\n    fn A() : this.value = 10, this.pointer = nullptr { this.pointer = &this.value; }')
    prove_case('nested_setup_changes_parent_pointee',nesting.replace('this.value = a.value {}',
               'this.value = a.value { *a.pointer = 12; }'),'restores its incoming observable state')
    prove_case('failed_nested_setup_changes_parent_pointee',nesting.replace(
               'fn B(A& a) : this.value = a.value {}',
               'fn B(A& a) ! bool { *a.pointer = 12; raise true; }'),
               'restores its incoming observable state')
    restored_nesting = nesting.replace(
        'fn B(A& a) : this.value = a.value {}\n        fn ~B() {}',
        'mut i32* owner;\n        fn B(A& a) : this.value = a.value, this.owner = a.pointer { *a.pointer = 12; }\n'
        '        fn ~B() { *this.owner = 10; }')
    prove_case('nested_setup_restores_parent_on_teardown',restored_nesting)
    prove_case('failed_nested_setup_preserves_parent',nesting.replace(
               'fn B(A& a) : this.value = a.value {}', 'fn B(A& a) ! bool { raise true; }'),
               native_status=1)
    prove_case('readonly_nested_parent',nesting)
    # The runner always supplies a const parent. An unrelated mutable
    # overload remains an ordinary constructor but is never selected by it.
    overloaded = nesting.replace('fn B(A& a) : this.value = a.value {}',
                                  'fn B(A& a) : this.value = a.value {}\n        fn B(mut A& a) : this.value = 99 { a.value = 12; }')
    prove_case('const_parent_overload_selected',overloaded)

    def reject_const_violation(name, source, diagnostic):
        for proofs in ('true', 'false'):
            case = root / (name + '-' + proofs)
            case.mkdir()
            (case / 'main.cb').write_text(source)
            (case / 'cinnabar.yaml').write_text((proof_root / 'cinnabar.yaml').read_text().replace('proofs: true', 'proofs: ' + proofs))
            binary = case / '.build/checks' / ('app.exe' if sys.platform == 'win32' else 'app')
            for operation in ('check', 'build'):
                result = run([str(compiler), '--batch', operation, str(case/'cinnabar.yaml'),'app'],cwd=case)
                assert result.returncode != 0 and diagnostic in result.stdout, (name,proofs,operation,result.stdout)
                assert not binary.exists(), name
        print('PASS', name)

    reject_const_violation('mutable_test_receiver', simple.replace('fn check(this)', 'fn check(mut this)'),
                           'test harness receiver must be const')
    reject_const_violation('mutable_enclosing_receiver',nesting.replace('fn B(A& a)', 'fn B(mut A& a)'),
                           'constructor accepting a const enclosing reference')
    reject_const_violation('direct_test_field_write',simple.replace('*this.pointer = 11;', 'this.value = 11;'),
                           'immutable')
    reject_const_violation('direct_enclosing_field_write',nesting.replace('this.value = a.value {}',
                           'this.value = a.value { a.value = 12; }'), 'immutable')
