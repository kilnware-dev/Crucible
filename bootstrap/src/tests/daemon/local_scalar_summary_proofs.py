"""Reusable local function transitions preserve facts and never cache effects."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
sys.path.insert(0,str(Path(__file__).resolve().parents[4] / 'tests'))
from shell_runner import Shell

manifest='''version: "2026.12"
project:
  name: LocalScalarSummaries
default_target: app
defaults:
  profile: proof
profiles:
  proof:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
chain='''fn leaf(u32 value) -> u32 { return value * 7; }
fn nested(u32 value) -> u32 { return leaf(value) + 2; }
fn main(i32 argc, char** argv) -> i32 {
    u32 total = 0;
'''+''.join('    total = total + nested(3);\n' for _ in range(250))+'''    return (i32)total - 5750;
}
'''
partition='''fn in_bounds(i32 index) -> bool {
    if (index < 0) { return false; }
    if (index >= 2) { return false; }
    return true;
}
fn main(i32 argc, char** argv) -> i32 {
    if (!in_bounds(argc)) { return 0; }
    u08[2] bytes;
    return (i32)bytes[argc];
}
'''
# The first call uses a genuinely unknown input. The following distinct
# constants should reuse the same total piecewise relation, not specialize
# into hundreds of separate interpreted bodies.
partition_reused='''fn small(i32 value) -> bool {
    if (value < 0) { return false; }
    if (value >= 2) { return false; }
    return true;
}
fn main(i32 argc, char** argv) -> i32 {
    if (small(argc)) { }
'''+''.join(f'    if (small({value})) {{ return 1; }}\n' for value in range(2,102))+'''    return 0;
}
'''
stateful='''mut i32 counter = 0;
fn tick(i32 value) -> i32 { counter = counter + value; return counter; }
fn main(i32 argc, char** argv) -> i32 {
    if (tick(1) != 1) { return 1; }
    return tick(1) - 2;
}
'''
bad='''fn divide(i32 divisor) -> i32 { return 12 / divisor; }
fn main(i32 argc, char** argv) -> i32 {
    if (divide(3) != 4) { return 1; }
    return divide(0);
}
'''
alias='''fn identity(i32 value) -> i32 { return value; }
fn main(i32 argc, char** argv) -> i32 {
    if (identity(argc) != 1) { return 0; }
    u08[2] values;
    return (i32)values[argc];
}
'''
recursive='''fn fibonacci(u32 count) -> u32 {
    if (count < 2) { return count; }
    return fibonacci(count - 1) + fibonacci(count - 2);
}
fn main(i32 argc, char** argv) -> i32 {
    if (fibonacci(20) != 6765) { return 1; }
    return (i32)fibonacci(20) - 6765;
}
'''
mutual='''fn even(u32 count) -> bool {
    if (count == 0) { return true; }
    return odd(count - 1);
}
fn odd(u32 count) -> bool {
    if (count == 0) { return false; }
    return even(count - 1);
}
fn main(i32 argc, char** argv) -> i32 {
    if (!even(20) || odd(20)) { return 1; }
    return 0;
}
'''
recursive_memory='''fn fill(mut u08* pointer, usize count) {
    if (count == 0) { return; }
    pointer[count - 1] = 7;
    fill(pointer,count - 1);
}
fn main(i32 argc, char** argv) -> i32 {
    u08[8] bytes;
    fill((mut u08*)&bytes[0],8);
    return (i32)bytes[7] - 7;
}
'''
no_progress='''fn recurse(u32 count) -> u32 { return recurse(count); }
fn main(i32 argc, char** argv) -> i32 { return (i32)recurse(1); }
'''
oscillating=no_progress.replace('recurse(count);','recurse(1 - count);')
recursive_global='''mut u32 counter = 0;
fn touch(u32 count) -> u32 {
    if (count == 0) { return counter; }
    counter = counter + 1;
    return touch(count - 1);
}
fn main(i32 argc, char** argv) -> i32 {
    if (touch(3) != 3) { return 1; }
    return (i32)touch(3) - 6;
}
'''
recursive_caller_loop='''fn drain(mut u32& value, u32 depth) {
    if (depth > 0) { drain(@value,depth - 1); return; }
    while (value > 0) { value = value - 1; }
}
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 0) { return 0; }
    u32 value = (u32)argc;
    drain(@value,2);
    u08[1] bytes;
    return (i32)bytes[value];
}
'''
recursive_independent=recursive_caller_loop[:recursive_caller_loop.index('fn main')]+"""export fn run(u32 value) -> u32 {
    drain(@value,2);
    return value;
}
fn main(i32 argc, char** argv) -> i32 { return 0; }
"""
cases=[('recursive_exact_memoization',recursive,None,'exactHits',18),
       ('mutual_exact_recursion',mutual,None,None,0),
       ('recursive_memory_transition',recursive_memory,None,None,0),
       ('recursive_caller_scalar_loop',recursive_caller_loop,None,None,0),
       ('recursive_independent_effect_needs_summary',recursive_independent,'effectful recursive function requires a converged recursive state summary',None,0),
       ('recursive_caller_scalar_oob',recursive_caller_loop.replace('bytes[value]','bytes[value + 1]'),'CAT1010',None,0),
       ('recursive_caller_nonterminating_loop',recursive_caller_loop.replace('value > 0','value >= 0'),'loop did not converge',None,0),
       ('recursive_memory_bad_extent',recursive_memory.replace('(mut u08*)&bytes[0],8','(mut u08*)&bytes[0],9'),'CAT1010',None,0),
       ('recursive_no_progress',no_progress,'strictly progressing exact argument',None,0),
       ('recursive_oscillating_rank',oscillating,'strictly progressing exact argument',None,0),
       ('recursive_export_requires_symbolic_proof',recursive.replace('fn fibonacci','export fn fibonacci',1),'recursive state summary',None,0),
       ('recursive_global_never_memoized',recursive_global,None,None,0),
       ('exact_call_chain',chain,None,'exactHits',249),
       ('partition_refines_caller',partition,None,'partitionHits',1),
       ('partition_reused_for_distinct_inputs',partition_reused,None,'partitionHits',100),
       ('partition_rejects_bad_range',partition.replace('!in_bounds','in_bounds'),'CAT1010',None,0),
       ('return_original_argument_identity',alias,None,'partitionHits',1),
       ('global_mutation_never_memoized',stateful,None,None,0),
       ('invalid_specialization_not_covered',bad,'nonzero divisor',None,0)]
for name,source,diagnostic,counter,minimum in cases:
    with tempfile.TemporaryDirectory(prefix='local-summary-'+name+'-') as tmp:
        project=Path(tmp)
        (project/'main.cb').write_text(source)
        (project/'cinnabar.yaml').write_text(manifest)
        command=[str(compiler),'--batch','build','cinnabar.yaml','app']
        binary=project/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
        result=subprocess.run(command,cwd=project,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
        if diagnostic:
            assert result.returncode!=0 and 'CAT1010' in result.stdout and diagnostic in result.stdout,(name,result.stdout)
            assert not binary.exists(),name
        else:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(binary)],timeout=10).returncode==0,name
            if counter or name in ('global_mutation_never_memoized','recursive_global_never_memoized'):
                # A fresh workspace forces a revision-owned verification
                # rather than returning a persisted native artifact receipt.
                with tempfile.TemporaryDirectory(prefix='local-summary-report-') as report_dir:
                    root=Path(report_dir)
                    (root/'main.cb').write_text(source)
                    (root/'cinnabar.yaml').write_text(manifest)
                    with Shell([str(compiler),'--plain','--no-lsp',str(root/'cinnabar.yaml')],root,30) as shell:
                        shell.wait_for(lambda data:b'[app] Build succeeded' in data)
                        report=json.loads(next(line for line in shell.command('proofs app').decode().splitlines() if line.startswith('{')))
                        assert report['status']=='proved',name
                        stats=report['localScalarSummaries']
                        assert shell.finish().returncode==0
                if counter:
                    assert stats[counter]>=minimum,(name,stats)
                    if name=='exact_call_chain': assert stats['bodyEvaluations']<=4,(name,stats)
                    if name=='partition_reused_for_distinct_inputs': assert stats['bodyEvaluations']<=2,(name,stats)
                else:
                    assert stats['exactHits']==stats['partitionHits']==0,(name,stats)
                print(name,stats,flush=True)
            digest=hashlib.sha256(binary.read_bytes()).digest()
            (project/'cinnabar.yaml').write_text(manifest.replace('proofs: true','proofs: false'))
            result=subprocess.run(command,cwd=project,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
            assert result.returncode==0,(name,result.stdout)
            assert digest==hashlib.sha256(binary.read_bytes()).digest(),(name,'proofs changed emitted code')
        print(name,'PASS',flush=True)
