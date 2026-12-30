"""Exercise the same-target nested test runtime through the actual workspace check."""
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
                               ('missing_parent_constructor', 'constructor accepting mut enclosing&'),
                               ('invalid_name', 'expects a nonempty name string or null')]:
        rejected = build(target)
        assert 'Build failed' in rejected.stdout and diagnostic in rejected.stdout, rejected.stdout
    interactive = run([str(compiler), '--plain', '--no-lsp', str(manifest)], cwd=root,
                      input='check nested\ncheck failure\nexit\n')
    assert 'Check passed' in interactive.stdout and 'Check failed' in interactive.stdout, interactive.stdout
    manifest.write_text(manifest.read_text().replace('profile: checks', 'profile: release'))
    release = build('nested')
    assert release.returncode == 0 and 'Build succeeded' in release.stdout, release.stdout
    release = application('nested', 'release', checks=True)
    assert release.returncode == 0 and release.stdout.splitlines() == ['ordinary entry'], release.stdout
    print('PASS native nested harness, constructor failure, sibling continuation, release exclusion, and CLI check')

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
        fn B(mut A& a) : this.value = a.value {}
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
