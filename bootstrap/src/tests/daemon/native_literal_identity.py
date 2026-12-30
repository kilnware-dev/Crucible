"""Retained symbolic pointer identity is differential-tested against full native builds."""
import pathlib, re, subprocess, sys, tempfile
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / 'tests'))
from shell_runner import Shell
compiler=pathlib.Path(sys.argv[1]).resolve()

for optimization in ('O0','O2'):
    with tempfile.TemporaryDirectory(prefix='crucible-native-literal-identity-') as where:
        project=pathlib.Path(where)/'resident'; project.mkdir()
        reference=pathlib.Path(where)/'reference'; reference.mkdir()
        manifest=(
            'version: "2026.12"\ndefault_target: app\nprofiles:\n  debug:\n'
            f'    optimization: {optimization}\n    proofs: false\n    debug: false\n    tests: false\n'
            'targets:\n  app:\n    type: executable\n    entry: main.cb\n'
        )
        for p in (project,reference): (p/'cinnabar.yaml').write_text(manifest)
        def text(shift,get_a,get_b):
            return (
                f'fn shift(i32 x) -> i32 {{ {shift} }}\n'
                'meta const char* first = "identical";\n'
                'meta const char* second = "identical";\n'
                'fn a() -> char* { return first; }\n'
                f'fn a_again() -> char* {{ {get_a} }}\n'
                'fn b() -> char* { return second; }\n'
                f'fn b_again() -> char* {{ {get_b} }}\n'
                'fn main(i32 argc, char** argv) -> i32 {\n'
                '    if (a() != a_again() || b() != b_again()) { return 90; }\n'
                '    return shift(argc);\n}\n'
            )
        cases=[
            ('initial','return x + 1;','return first;','return second;'),
            ('coordinate rebase','return (x + 1) + 1;','return first;','return second;'),
            ('shared identity replay','return (x + 1) + 1;','char* copy = first; return copy;','return second;'),
            ('different same-content provenance','return (x + 1) + 1;','char* copy = first; return copy;','return first;'),
            ('restore provenance','return (x + 1) + 1;','char* copy = first; return copy;','return second;'),
        ]
        source=project/'main.cb'
        source.write_text(text(*cases[0][1:]))
        with Shell([str(compiler),'--plain','--no-lsp','--incremental-native',str(project/'cinnabar.yaml')],project,timeout=90) as shell:
            for index,(name,*parts) in enumerate(cases):
                offset=len(shell.output()) if index else 0
                if index: source.write_text(text(*parts))
                out=shell.wait_for(lambda d:b'[app] Build succeeded' in d or b'[app] Build failed' in d,start=offset)
                assert b'[app] Build succeeded' in out,out
                result=subprocess.run([str(project/'.build/debug'/('app.exe' if sys.platform=='win32' else 'app'))],cwd=project).returncode
                (reference/'main.cb').write_text(text(*parts))
                build=subprocess.run([str(compiler),'--batch','build',str(reference/'cinnabar.yaml'),'app'],cwd=reference,capture_output=True,text=True)
                assert build.returncode==0,build.stdout+build.stderr
                expected=subprocess.run([str(reference/'.build/debug'/('app.exe' if sys.platform=='win32' else 'app'))],cwd=reference).returncode
                stats=shell.command('stats app').decode(errors='replace')
                line=re.search(r'native_units_materialized=.*',stats)
                print(optimization,name,'resident',result,'fresh',expected,line.group(0) if line else '',flush=True)
                assert result==expected,(name,result,expected)
                if index:
                    assert 'native_replayed_bodies=1' in stats and 'native_projection_used=0' in stats, stats
            assert shell.finish().returncode==0
print('Symbolic pointer identity differential proof PASS')
