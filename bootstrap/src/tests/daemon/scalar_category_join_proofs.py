"""Closed scalar category summaries join identical outcomes conservatively."""
from pathlib import Path
import subprocess
import sys
import tempfile
import json

compiler=Path(sys.argv[1]).resolve()
sys.path.insert(0,str(Path(__file__).resolve().parents[4]/'tests'))
from shell_runner import Shell
manifest='''version: "2026.12"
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
'''
source='''enum class category : u08 { selected, other }
fn classify(i32 value) -> category {
    if (value == 2 || value == 4 || value == 8 || value == 12 || value == 20) {
        return category::selected;
    }
    return category::other;
}
fn main(i32 argc, char** argv) -> i32 {
    if (classify(argc) == category::selected) {
        u08[21] bytes;
        return (i32)bytes[argc];
    }
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='scalar-category-join-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    (path/'main.cb').write_text(source)
    with Shell([str(compiler),'--plain','--no-lsp',str(path/'cinnabar.yaml')],path,30) as shell:
        shell.wait_for(lambda data:b'[app] Build succeeded' in data)
        report=json.loads(next(line for line in shell.command('proofs app').decode().splitlines() if line.startswith('{')))
        assert report['status']=='proved' and report['localScalarSummaries']['partitionHits']>=1,report
        assert shell.finish().returncode==0
    binary=path/'.build/checked'/('app.exe' if sys.platform=='win32' else 'app')
    assert subprocess.run([binary,'one'],timeout=10).returncode==0
    print('category summary preserves joined in-bounds proof PASS',flush=True)
    (path/'main.cb').write_text(source.replace('u08[21]','u08[20]'))
    checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
    assert checked.returncode!=0 and 'CAT1010' in checked.stdout+checked.stderr,checked.stdout+checked.stderr
    print('category join cannot hide real out-of-bounds case PASS',flush=True)
