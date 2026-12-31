"""Check/build share validation and report only actual phase work."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell, STATUS

compiler = str(Path(sys.argv[1]).resolve())
manifest = '''version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: {proofs}
targets:
  app:
    type: {kind}
    entry: main.cb
'''
good = 'fn main(i32 argc, char** argv) -> i32 { return 0; }\n'
bad_proof = 'fn main(i32 argc, char** argv) -> i32 { i32* ptr = nullptr; return *ptr; }\n'
phase = re.compile(r'^\[compile\] app check (?:took|failed after) (?:<1|\d+) ms(?: \(proofs disabled\))?(?:; generation (?:took|failed after) (?:<1|\d+) ms)?$', re.M)


def fixture(root, source, kind='executable', proofs=True):
    root.mkdir()
    (root / 'cinnabar.yaml').write_text(manifest.format(proofs=str(proofs).lower(), kind=kind))
    (root / 'main.cb').write_text(source)


def run(root, command, success=True):
    r = subprocess.run([compiler, '--batch', command, 'cinnabar.yaml', 'app'],
                       cwd=root, capture_output=True, text=True, timeout=60)
    assert (r.returncode == 0) == success, r
    matches = phase.findall(r.stdout)
    assert len(matches) == 1, r
    assert re.search(rf'^\[{command}\] app took (?:<1|\d+) ms$', r.stdout, re.M), r
    return matches[0], r


with tempfile.TemporaryDirectory(prefix='crucible-timing-') as directory:
    root = Path(directory)
    app = root / 'app'
    fixture(app, good)
    timing, checked = run(app, 'check')
    assert 'check took' in timing and 'generation' not in timing and 'disabled' not in timing, checked
    assert not list((app / '.build').rglob('*.cbi')) and not list((app / '.build').rglob('app.exe' if sys.platform == 'win32' else 'app')), checked
    timing, built = run(app, 'build')
    assert 'check took' in timing and 'generation took' in timing, built
    assert built.stdout.count('[compile] Reading inputs app') == 1, built
    binary = app / '.build/checked' / ('app.exe' if sys.platform == 'win32' else 'app')
    assert subprocess.run([binary], timeout=10).returncode == 0
    print('PASS fresh check and single-pass native build timing', flush=True)

    failed = root / 'proof_failed'
    fixture(failed, bad_proof)
    for command in ('check', 'build'):
        timing, r = run(failed, command, False)
        assert 'CAT1010' in r.stdout + r.stderr, r
        assert 'check failed after' in timing and 'generation' not in timing, r
        assert 'Emitting native artifact' not in r.stdout, r
    print('PASS proof failure never reports generation', flush=True)

    disabled = root / 'disabled'
    fixture(disabled, good, proofs=False)
    for command in ('check', 'build'):
        timing, r = run(disabled, command)
        assert 'proofs disabled' in timing, r
        assert ('generation took' in timing) == (command == 'build'), r
    print('PASS explicit proof-disabled phase label', flush=True)

    link_failed = root / 'link_failed'
    fixture(link_failed, 'extern "C" fn cinnabar_missing_linker_symbol();\n' +
            good.replace('return 0;', 'cinnabar_missing_linker_symbol(); return 0;'), proofs=False)
    timing, r = run(link_failed, 'check')
    assert 'check took' in timing and 'generation' not in timing, r
    timing, r = run(link_failed, 'build', False)
    assert 'check took' in timing and 'generation failed after' in timing, r
    print('PASS generation failure after a successful check is not a check failure', flush=True)

    lib = root / 'library_check_failure'
    # Before shared in-memory interface preparation, check succeeded on
    # this target while build rejected the missing source-backed module.
    fixture(lib, 'abstract #memory storage;\n', kind='static')
    for command in ('check', 'build'):
        timing, r = run(lib, command, False)
        assert 'abstract contracts require a source-backed module interface' in r.stdout + r.stderr, r
        assert 'check failed after' in timing and 'generation' not in timing, r
        assert 'Emitting native artifact' not in r.stdout, r
    assert not list((lib / '.build').rglob('*.cbi')), lib
    print('PASS formerly build-only interface failure now rejected by check', flush=True)

    valid_interface = root / 'valid_interface'
    fixture(valid_interface, 'module api { }\n', kind='interface')
    timing, r = run(valid_interface, 'check')
    assert 'generation' not in timing and not list((valid_interface / '.build').rglob('*.cbi')), r
    timing, r = run(valid_interface, 'build')
    assert 'generation took' in timing and (valid_interface / '.build/checked/app.cbi').is_file(), r
    print('PASS artifact-free interface check and later interface generation', flush=True)

    # Fresh explicit source check can coexist with a background build. Once
    # both lanes are ready, exact repeated requests must not replay old times.
    with Shell([compiler, "--no-lsp"], app, 60) as shell:
        first = shell.complete('build', 'app')
        assert STATUS.findall(first)[-1] == b'Build succeeded', first
        first_check = shell.complete('check', 'app')
        assert STATUS.findall(first_check)[-1] == b'Check succeeded', first_check
        for command in ('build', 'check'):
            repeated = shell.complete(command, 'app')
            assert b'[compile] app check ' not in repeated, repeated
        assert shell.finish().returncode == 0
    print('PASS cached interactive requests do not replay old phase timing', flush=True)
