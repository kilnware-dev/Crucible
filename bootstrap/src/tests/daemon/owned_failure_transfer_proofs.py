"""Returning an owned failure transfers its actual live subobject resources."""
from pathlib import Path
import subprocess
import sys
import tempfile
import json

compiler=Path(sys.argv[1]).resolve()
repo=Path(__file__).resolve().parents[4]
platform={'linux':'Linux','win32':'Windows'}[sys.platform]
manifest='''version: "2026.12"
defaults:
  platform: host
  profile: checked
platforms:
  host:
    triple: host
    types:
      - std::platform::'''+platform+'''
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - '''+json.dumps((repo/'libs').as_posix())+'\n'
source='''include <std>; import <std>; include <clib>; import <clib>;
fn failure() ! std::error | std::allocation_failure | std::overflow {
    std::string message;
    @message.assign("owned before failure transport", 30) ?? {
        case void: yield;
        default cause: raise $cause;
    };
    raise std::error($message);
}
fn main(i32 argc, char** argv) -> i32 {
    failure() ?? {
        case void: return 1;
        case std::error detail: {
            if (detail.message.size()!=30) { return 2; }
            return 0;
        }
        default: return 3;
    };
    return 4;
}
'''
leak=source.replace('    std::string message;', '''    mut void* unrelated=clib::malloc(1);
    if (unrelated == nullptr) { raise std::error("allocation failed"); }
    std::string message;''')
with tempfile.TemporaryDirectory(prefix='owned-failure-transfer-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    (path/'main.cb').write_text(source)
    built=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
    assert built.returncode==0,built.stdout+built.stderr
    binary=path/'.build/checked'/('app.exe' if sys.platform=='win32' else 'app')
    assert subprocess.run([binary],timeout=10).returncode==0
    print('preexisting heap backing transported by returned failure PASS',flush=True)
    (path/'main.cb').write_text(leak)
    checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
    assert checked.returncode!=0 and 'owned resource unreleased' in checked.stdout+checked.stderr,checked.stdout+checked.stderr
    print('unrelated heap resource remains an outstanding obligation PASS',flush=True)
