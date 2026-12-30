"""Resident semantic body queries reuse stable declarations across source edits."""
import pathlib
import re
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell

compiler = pathlib.Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="crucible-semantic-replay-") as temporary:
    root = pathlib.Path(temporary)
    manifest=root/'cinnabar.yaml'; source=root/'main.cb'
    manifest.write_text('version: "2026.12"\ndefault_target: app\nprofiles:\n  debug:\n    optimization: O2\n    proofs: false\n    debug: false\n    tests: false\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n')
    (root/'helper.cb').write_text('export fn helper(i32 x) -> i32 { return x + 7; }\n')
    def text(body,interface='i32'):
        return ('include "helper.cb"; import "helper.cb";\n'
                'meta inline fn leaf(i32 x) -> '+interface+' { '+body+' }\n'
                'fn other(i32 x) -> i32 { return x + 4; }\n'
                'fn main(i32 argc, char** argv) -> i32 { return leaf(argc) + other(argc); }\n')
    source.write_text(text('return x + 1;'))
    with Shell([str(compiler),'--plain','--no-lsp','--incremental-native',str(manifest)],root,timeout=90) as shell:
        def wait(start=0):
            report=shell.wait_for(lambda d:b'[app] Build succeeded' in d or b'[app] Build failed' in d,start=start)
            return b'[app] Build succeeded' in report
        def verify(expected):
            out=subprocess.run([str(artifact)],cwd=root).returncode
            assert out==expected,(out,expected)
        def stats():
            t=shell.command('stats app').decode(errors='replace'); print(t,flush=True)
            m=re.search(r'semantic_bodies_reused=(\d+) semantic_bodies_rebuilt=(\d+) semantic_replay_fallbacks=(\d+)',t)
            ast=re.search(r'AST files reused: (\d+)',t)
            charge=re.search(r'ast_cache_bytes=(\d+)',t)
            assert m and ast and charge,t
            return (*map(int,m.groups()),int(ast.group(1)),int(charge.group(1)))
        assert wait()
        artifact=root/'.build/debug'/('app.exe' if sys.platform=='win32' else 'app')
        verify(7); cold=stats(); print('COLD',cold); assert cold[4]>0,cold
        for name,body,expected in [('literal','return x + 2;',8),('expression','return (x + 1) + 2;',9),('control-flow','if (x == 1) { return x + 4; } return x + 3;',10),
            ('new-local','i32 value = x + 3; return value;',9),
            ('two-locals','i32 first = x + 1;\n i32 second = x + 2; return first + second;',10),
            ('reordered-lines','i32 second = x + 2;\n i32 first = x + 1; return first + second;',10)]:
            offset=len(shell.output());start=time.monotonic();source.write_text(text(body));assert wait(offset); verify(expected);counts=stats()
            print(name,time.monotonic()-start,counts,flush=True)
            assert counts[0]>=3 and counts[1]==1 and counts[2]==0 and counts[3]>=1 and counts[4]>0,(name,counts)
        # A new graph dependency must conservatively perform a full replay.
        offset=len(shell.output());source.write_text(text('return helper(x);'));assert wait(offset);verify(13)
        counts=stats();assert counts[0]==0 and counts[2]==1 and counts[3]==0,counts
        # Invalid source cannot publish a replacement.
        old=artifact.read_bytes();offset=len(shell.output());source.write_text(text('return +;'));assert not wait(offset)
        assert artifact.read_bytes()==old;verify(13)
        # A declaration signature edit must not reuse the previous graph.
        offset=len(shell.output());source.write_text(text('return x + 1;','i64'));assert not wait(offset)
        assert artifact.read_bytes()==old
        offset=len(shell.output());source.write_text(text('return x + 1;'));assert wait(offset);verify(7)
        assert shell.finish().returncode==0
print('semantic body replay proof PASS', flush=True)
