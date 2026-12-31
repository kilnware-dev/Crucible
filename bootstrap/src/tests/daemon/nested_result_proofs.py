"""A fallible function's success transport can contain an ordinary tagged union."""
from pathlib import Path
import subprocess
import sys
import tempfile
import json

compiler=Path(sys.argv[1]).resolve()
repo=Path(__file__).resolve().parents[4]
manifest='''version: "2026.12"
defaults:
  platform: host
  profile: checked
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
  linux:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux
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
scalar='''class selected { i32 number; fn selected(i32 number) : this.number = number {} }
class rejected { i32 number; fn rejected(i32 number) : this.number = number {} }
class failed {}
fn choose(i32 code) -> selected | rejected ! failed {
    if (code < 0) { raise failed(); }
    if (code == 0) { return selected(17); }
    return rejected(9);
}
fn main(i32 argc, char** argv) -> i32 {
    return choose(argc) ?? {
        case selected value: yield value.number - 17;
        case rejected value: yield value.number - 9;
        case failed: yield 0;
    };
}
'''
# The nested value must preserve pointer provenance through its ordinary
# alternative and its outer success transport; it cannot extend local lifetime.
stale='''class selected { i32* pointer; fn selected(i32* pointer) : this.pointer = pointer {} }
class rejected {}
class failed {}
fn choose() -> selected | rejected ! failed {
    i32 local=17;
    return selected(&local);
}
fn main(i32 argc, char** argv) -> i32 {
    return choose() ?? {
        case selected value: yield *value.pointer;
        case rejected: yield 0;
        case failed: yield 0;
    };
}
'''
owned='''include <std>; import <std>;
fn choose(i32 code) -> std::not_found | std::permission_denied ! std::allocation_failure | std::overflow {
    if (code == 0) { return std::not_found("name"); }
    return std::permission_denied("file");
}
fn main(i32 argc, char** argv) -> i32 {
    return choose(argc) ?? {
        case std::not_found detail: yield (i32)detail.resource.size() - 4;
        case std::permission_denied detail: yield (i32)detail.resource.size() - 4;
        default failure: yield 0;
    };
}
'''
with tempfile.TemporaryDirectory(prefix='nested-result-proof-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    for key,source,diagnostic in [('scalar_alternatives',scalar,None),('stale_nested_pointer',stale,'invalidated lifetime'),('owned_string_alternatives',owned,None)]:
        (path/'main.cb').write_text(source)
        checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
        output=checked.stdout+checked.stderr
        assert (checked.returncode==0 if diagnostic is None else checked.returncode!=0 and diagnostic in output),(key,output)
        print(key,'PASS',flush=True)
        if diagnostic is None:
            built=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
            assert built.returncode==0,built.stdout+built.stderr
            binary=path/'.build/checked'/('app.exe' if sys.platform=='win32' else 'app')
            assert subprocess.run([binary],timeout=10).returncode==0,key
            print(key,'native PASS',flush=True)
