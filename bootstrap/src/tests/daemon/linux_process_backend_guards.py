"""Verify the independently callable Linux backend rejects invalid input before touching storage."""
import pathlib, subprocess, tempfile, sys

if sys.platform != "linux":
    print("Linux backend witness skipped on non-Linux host")
    raise SystemExit(0)
comp=pathlib.Path(sys.argv[1]).resolve(); repo=pathlib.Path(__file__).resolve().parents[4]
manifest=f'''version: "2026.12"
defaults:
  profile: checked
  platform: native
platforms:
  native:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux
profiles:
  checked:
    optimization: O0
    proofs: true
    tests: false
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - "{(repo/'libs').as_posix()}"
'''
source=(repo/'libs/std/platform/linux/process.cb').read_text()
source='include <std>;\ninclude <linux>;\n'+source.replace('import "../../process/types.cb";','import <std::process>;').replace('export fn execute_native(', 'fn execute_native_probe(')
main='''
fn main(i32 argc, char** argv) -> i32 {
    std::string_view empty;
    std::span<std::string_view> no_arguments;
    std::process_failure failure = std::execute_native_probe(empty, no_arguments) ?? {
        case std::process_failure detail: yield detail;
        default: return 1;
    };
    if (failure.kind != std::process_failure_kind::invalid_executable) { return 2; }
    std::span<std::string_view> huge(nullptr, usize::max);
    std::overflow failure_amount = std::execute_native_probe("/bin/true", huge) ?? {
        case std::overflow detail: yield detail;
        default: return 3;
    };
    if (failure_amount.amount != (i128)usize::max + 2) { return 4; }
    return 0;
}
'''
cases=[
    ('backend_guards',source+main,None),
    ('missing_empty_guard',source.replace("executable.empty() || ", "",1)+main,
        ('null pointer','invalid region')),
    ('missing_overflow_guard',source.replace(
        "        if (arguments.size() > usize::max - 2) {\n            return overflow((i128)arguments.size() + 2);\n        }\n","",1)+main,
        ('null pointer','invalid region')),
]
for name,body,diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix='linux-process-guard-' + name) as work:
        p=pathlib.Path(work)
        (p/'cinnabar.yaml').write_text(manifest)
        (p/'main.cb').write_text(body)
        result=subprocess.run([str(comp),'--batch','build',str(p/'cinnabar.yaml'),'app'],
            text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        binaries=list((p/'.build/checked').rglob('app'))
        if diagnostics:
            assert result.returncode!=0 and 'CAT1010' in result.stdout, (name,result.stdout)
            assert any(diag in result.stdout for diag in diagnostics), (name,result.stdout)
            assert not binaries, (name,binaries)
        else:
            assert result.returncode==0 and len(binaries)==1, (name,result.stdout)
            assert subprocess.run([str(binaries[0])],timeout=10).returncode==0,name
        print(name,'PASS',flush=True)
