"""Exact CRT startup input proof: semantic-only; no process execution."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
providers=Path(__file__).resolve().parents[4]/'libs'
manifest='''version: "2026.12"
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
defaults:
  platform: host
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
providers:
  - type: directory
    path: ''' + json.dumps(providers.as_posix()) + '\n' + '''targets:
  app:
    type: executable
    entry: main.cb
'''
cases=[
    ('guarded-runtime-string', 'fn main(i32 argc, char** argv) -> i32 { if (argc > 1) { discard argv[1][0]; } return 0; }', True, False),
    ('guarded-runtime-string-view', 'include <std>; import <std::string_view>; fn main(i32 argc, char** argv) -> i32 { if (argc > 1 && std::string_view(argv[1]) == "--generate-interface") { return 1; } return 0; }', True, False),
    ('actual-sentinel', 'fn main(i32 argc, char** argv) -> i32 { if (argv[argc] != nullptr) { mut i32* bad=nullptr; *bad=1; } return 0; }', True, False),
    ('unguarded-slot', 'fn main(i32 argc, char** argv) -> i32 { discard argv[1]; return 0; }', False, False),
    ('null-sentinel-is-not-string', 'fn main(i32 argc, char** argv) -> i32 { discard argv[argc][0]; return 0; }', False, False),
    ('escaped-string-invalidates-reread', 'extern "C" abstract fn expose(char* text) { expose(text); } fn main(i32 argc,char** argv)->i32 { if(argc>1) { expose(argv[1]); discard argv[1][0]; } return 0; }', False, False),
    ('escaped-string-invalidates-old-alias', 'extern "C" abstract fn expose(char* text) { expose(text); } fn main(i32 argc,char** argv)->i32 { if(argc>1) { char* old=argv[1]; expose(argv[1]); discard old[0]; } return 0; }', False, False),
    ('escaped-vector-invalidates-reread', 'extern "C" abstract fn expose(char** args) { expose(args); } fn main(i32 argc,char** argv)->i32 { if(argc>1) { expose(argv); discard argv[1][0]; } return 0; }', False, False),
    ('vector-address-bits-invalidates-reread', 'fn main(i32 argc,char** argv)->i32 { if(argc>1) { discard (usize)argv; discard argv[1][0]; } return 0; }', False, False),
    ('string-address-bits-invalidates-reread', 'fn main(i32 argc,char** argv)->i32 { if(argc>1) { discard (usize)argv[1]; discard argv[1][0]; } return 0; }', False, False),
    ('loop-address-bits-invalidates-after-summary', 'fn main(i32 argc,char** argv)->i32 { if(argc>1) { char* saved=argv[1]; for(i32 i=0;i<1000;++i) { discard (usize)saved; } discard argv[1][0]; } return 0; }', False, False),
    ('past-sentinel', 'fn main(i32 argc, char** argv) -> i32 { discard argv[(usize)argc+1]; return 0; }', False, False),
    ('ordinary-native-helper-not-startup', 'extern "C" fn helper(i32 argc, char** argv) -> i32 { if(argc>1) { discard argv[1][0]; } return 0; } fn main(i32 argc,char** argv)->i32 { return 0; }', False, False),
    ('static-library-main-not-startup', 'fn main(i32 argc, char** argv) -> i32 { if(argc>1) { discard argv[1][0]; } return 0; }', False, True),
]
for name,source,accepted,library in cases:
    with tempfile.TemporaryDirectory(prefix='native-argv-'+name) as tmp:
        root=Path(tmp); config=root/'cinnabar.yaml'; config.write_text(manifest.replace('type: executable','type: static') if library else manifest)
        (root/'main.cb').write_text(source)
        result=subprocess.run([str(compiler),'--batch','check',str(config),'app'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
        assert (result.returncode==0 if accepted else result.returncode!=0 and 'CAT1010' in result.stdout),(name,result.stdout)
        if name=='loop-address-bits-invalidates-after-summary':
            assert 'native executable argument storage escaped its readonly startup contract' in result.stdout,(name,result.stdout)
        print(name,'PASS',flush=True)
