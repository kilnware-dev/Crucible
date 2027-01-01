"""Exact Windows default-CRT aligned release preserves checked lifetime semantics."""
from pathlib import Path
import subprocess, sys, tempfile

compiler=Path(sys.argv[1]).resolve(); repo=Path(__file__).resolve().parents[4]
manifest=f'''version: "2026.12"
defaults:
  profile: checked
  platform: windows
platforms:
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - "{(repo/'libs').as_posix()}"
'''
base='include <clib>; import <clib>;\n'
entry='fn main(i32 argc, char** argv) -> i32 { BODY return 0; }\n'
alloc='mut i32* storage=(mut i32*)clib::_aligned_malloc(64,16); if (storage==nullptr) { return 0; }\n'
ordinary='mut void* storage=clib::malloc(64); if (storage==nullptr) { return 0; }\n'
free='clib::_aligned_free(storage);'
cases=[
 ('valid_release',base,alloc+'new i32(7) @ (storage); discard $*storage; '+free,None),
 ('null_release',base,'clib::_aligned_free(nullptr);',None),
 ('wrong_family',base,ordinary+free,'release requires abstract memory runtime::aligned_heap provenance'),
 ('stack_release',base,'i32 storage=7; clib::_aligned_free(&storage);','release requires abstract memory runtime::aligned_heap provenance'),
 ('interior_release',base,alloc+'clib::_aligned_free(storage+1);','release requires the base address'),
 ('double_release',base,alloc+free+free,'release requires a live resource'),
 ('live_placement',base,alloc+'new i32(7) @ (storage); '+free,'destroy all placement-constructed objects'),
 ('stale_alias',base,alloc+'mut i32* alias=storage; '+free+'new i32(7) @ (alias);','lifetime'),
 ('unsupported_handler',base+'extern "C" fn _set_invalid_parameter_handler(mut void* callback) -> mut void*;\n',
  'discard _set_invalid_parameter_handler(nullptr);','native CRT allocator callback configuration'),
]
with tempfile.TemporaryDirectory(prefix='default-aligned-crt-release-') as name:
 root=Path(name); (root/'cinnabar.yaml').write_text(manifest)
 for label,prefix,body,expected in cases:
  (root/'main.cb').write_text(prefix+entry.replace('BODY',body))
  checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
  output=checked.stdout+checked.stderr
  assert (checked.returncode==0 if expected is None else checked.returncode!=0 and 'CAT1010' in output and expected in output),(label,output)
  print(label,'PASS',flush=True)
