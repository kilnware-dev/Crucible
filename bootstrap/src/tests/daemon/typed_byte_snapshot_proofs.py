"""Preserve actual known byte cells through a checked exact typed-prefix copy."""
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
source='''include <std>; import <std::string>; import <std::error>;
fn main(i32 argc, char** argv) -> i32 {
    std::string text;
    @text.assign("abcd", 4) ?? { case void: yield; default: return 0; };
    if (text.data()[0]!='a' || text.data()[3]!='d') {
        char* pointer=text.data(); return (i32)pointer[99];
    }
    @text.assign(text.data()+1, 3) ?? { case void: yield; default: return 0; };
    if (text.data()[0]!='b' || text.data()[2]!='d' || text.data()[3]!=0) {
        char* pointer=text.data(); return (i32)pointer[99];
    }
    return 0;
}
'''
changed=source.replace('if (text.data()[0]!=\'a\'','if (text.data()[0]!=\'z\'')
with tempfile.TemporaryDirectory(prefix='typed-byte-snapshot-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    (path/'main.cb').write_text(source)
    built=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
    assert built.returncode==0,built.stdout+built.stderr
    binary=path/'.build/checked'/('app.exe' if sys.platform=='win32' else 'app')
    assert subprocess.run([binary],timeout=10).returncode==0
    print('known byte copy and overlapping move preserve actual values PASS',flush=True)
    (path/'main.cb').write_text(changed)
    checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
    assert checked.returncode!=0 and 'CAT1010' in checked.stdout+checked.stderr,checked.stdout+checked.stderr
    print('different actual byte cannot hide out-of-bounds execution PASS',flush=True)
    if sys.platform.startswith('linux'):
        missing='''include <std>;
import <std::fs>;
import <std::error>;
import <std::string>;
fn main(i32 argc, char** argv) -> i32 {
    std::fs::file<std::fs::mode::read> absent("portable-file-does-not-exist.tmp") ?? {
        case std::not_found failure:
            if (!(std::string_view(failure.resource) == "portable-file-does-not-exist.tmp")) { return 20; }
            return 0;
        default: return 21;
    };
    return 22;
}
'''
        (path/'main.cb').write_text(missing)
        built=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
        assert built.returncode==0,built.stdout+built.stderr
        assert subprocess.run([binary],cwd=path,timeout=10).returncode==0
        print('real Linux missing-file proof and typed native error workflow PASS',flush=True)
