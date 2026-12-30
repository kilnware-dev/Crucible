"""Cached registration syntax cannot retain resolved paths or negative lookups."""
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell

compiler=pathlib.Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix='crucible-registration-replay-') as temporary:
    root=pathlib.Path(temporary)
    manifest=root/'cinnabar.yaml'
    manifest.write_text('version: "2026.12"\ndefault_target: app\nprofiles:\n  debug:\n    optimization: O0\n    proofs: false\n    debug: false\n    tests: false\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n    source-paths:\n      - shared\n')
    (root/'main.cb').write_text('include "bridge.cb"; import "bridge.cb";\nfn main(i32 argc, char** argv) -> i32 { return chosen(); }\n')
    bridge=root/'bridge.cb'
    exported='include "chosen.cb"; export { import "chosen.cb"; }\n'
    bridge.write_text(exported)
    (root/'shared').mkdir()
    (root/'shared/chosen.cb').write_text('export fn chosen() -> i32 { return 7; }\n')
    shadow=root/'chosen.cb'
    artifact=root/'.build/debug'/('app.exe' if sys.platform=='win32' else 'app')
    with Shell([str(compiler),'--plain','--no-lsp','--incremental-native',str(manifest)],root,90) as shell:
        def wait(offset=0, success=True):
            report=shell.wait_for(lambda d:b'[app] Build succeeded' in d or b'[app] Build failed' in d,start=offset)
            assert (b'[app] Build succeeded' in report)==success,report
        def run(expected):
            actual=subprocess.run([str(artifact)],cwd=root).returncode
            assert actual==expected,(actual,expected)
        wait();run(7)
        # The source directives have identical bytes, but a prior negative
        # higher-priority lookup now exists. Resolve paths from new inputs.
        offset=len(shell.output());shadow.write_text('export fn chosen() -> i32 { return 9; }\n');wait(offset);run(9)
        offset=len(shell.output());shadow.unlink();wait(offset);run(7)
        # Inherited export metadata must be invalidated with changed syntax.
        old=artifact.read_bytes();offset=len(shell.output());bridge.write_text('include "chosen.cb"; import "chosen.cb";\n');wait(offset,False)
        assert artifact.read_bytes()==old;run(7)
        offset=len(shell.output());bridge.write_text(exported);wait(offset);run(7)
        assert shell.finish().returncode==0
print('Exact registration lookup and inherited export invalidation PASS')
