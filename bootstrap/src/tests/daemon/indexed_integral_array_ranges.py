"""Bounded symbolic reads join current integral values, never weaken access or overflow."""
from pathlib import Path
import subprocess, sys, tempfile

compiler=Path(sys.argv[1]).resolve()
manifest="""version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
"""
source="""fn main(i32 argc, char** argv) -> i32 {
    i32[3] values = {1, 2, 3};

    if (argc >= 0 && argc < 3) {
        return values[(usize)argc] - 2;
    }

    return 0;
}
"""
cases=[
    ('exact-user-guarded-array',source,None),
    ('index-refinement-excludes-extreme',source.replace('{1, 2, 3}','{1, 2, -2147483648}').replace('argc < 3','argc < 2'),None),
    ('reachable-extreme-rejects-overflow',source.replace('{1, 2, 3}','{1, 2, -2147483648}'),'signed arithmetic requires proof'),
    ('unguarded-array-index',source.replace('argc < 3','argc < 4'),'access ends at byte 16 but only 12 bytes are proven available'),
    ('updated-exact-value',source.replace('    if (argc','    values[1] = -2147483648;\n    if (argc'),'signed arithmetic requires proof'),
    ('symbolic-write-not-stale',source.replace('        return','        values[(usize)argc] = -2147483648;\n        return'),'signed arithmetic requires proof'),
    ('alias-write-not-stale',source.replace('    if (argc','    mut i32* alias=&values[1]; *alias=-2147483648;\n    if (argc'),'signed arithmetic requires proof'),
    ('bounded-different-symbolic-write-not-stale',source.replace('        return','        usize index=(usize)argc;\n        if (argc<2) { values[index+1]=-2147483648; }\n        return').replace('values[(usize)argc] - 2','values[(usize)argc + 1] - 2').replace('argc < 3','argc < 2'),'signed arithmetic requires proof'),
    ('compact-zero-default',source.replace('i32[3] values = {1, 2, 3};','i32[3] values;'),None),
    ('compact-zero-exact-override',source.replace('i32[3] values = {1, 2, 3};','i32[3] values; values[1] = -2147483648;'),'signed arithmetic requires proof'),
]
for name,body,diagnostic in cases:
    with tempfile.TemporaryDirectory(prefix='indexed-array-range-'+name) as tmp:
        root=Path(tmp); config=root/'cinnabar.yaml';config.write_text(manifest);(root/'main.cb').write_text(body)
        result=subprocess.run([str(compiler),'--batch','check',str(config),'app'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
        assert (result.returncode==0 if diagnostic is None else result.returncode!=0 and 'CAT1010' in result.stdout and diagnostic in result.stdout),(name,result.stdout)
        print(name,'PASS',flush=True)
