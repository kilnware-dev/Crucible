"""Uniform class range induction keeps constructor/destructor and alias debt."""
import pathlib, subprocess, tempfile, sys
comp=pathlib.Path(sys.argv[1]).resolve(); repo=pathlib.Path(__file__).resolve().parents[4]
platform="Windows" if sys.platform=="win32" else "Linux"
triple="x86_64-pc-windows-msvc" if sys.platform=="win32" else "x86_64-unknown-linux-gnu"
manifest=f'''version: "2026.12"
defaults:
  profile: checked
  platform: native
platforms:
  native:
    triple: {triple}
    types:
      - std::platform::{platform}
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
preamble='''include <std>;
import <std::vector>;
import <std::memory>;
class Item {
  public:
    fn Item() : this.value = 7 {}
    fn ~Item() {}
    i32 value;
}
'''
source=preamble+'''fn main(i32 argc, char** argv) -> i32 {
    if (argc < 0 || argc > 200) { return 0; }
    usize count = (usize)argc + 96;
    std::vector<Item> items;
    @items.resize(count) ?? { case void: yield; default: return 0; };
    mut Item* raw = @items.data();
    if (raw[80].value != 7) { return 1; }
    return 0;
}
'''
strings=preamble.replace('import <std::memory>;','import <std::memory>;\nimport <std::string>;')+"""fn main(i32 argc, char** argv) -> i32 {
    if (argc < 0 || argc > 200) { return 0; }
    usize count = (usize)argc + 96;
    std::vector<std::string> items;
    @items.resize(count) ?? { case void: yield; default: return 0; };
    mut std::string* raw = @items.data();
    @raw[20].assign("retained",8) ?? { case void: yield; default: return 0; };
    @raw[80].assign("retired",7) ?? { case void: yield; default: return 0; };
    std::string& kept = raw[20];
    @items.resize(50) ?? { case void: yield; default: return 0; };
    if (kept.size()!=8 || kept.data()[0]!='r') {return 1;}
    return 0;
}
"""
retired_string=strings.replace('std::string& kept = raw[20];','std::string& kept = raw[80];').replace(
    "if (kept.size()!=8 || kept.data()[0]!='r') {return 1;}","return (i32)kept.size();")
relocated=strings.replace('    std::string& kept = raw[20];','    char* pointee = raw[80].data();').replace(
    '    @items.resize(50) ?? { case void: yield; default: return 0; };',
    '    @items.reserve(count+100) ?? { case void: yield; default: return 0; };').replace(
    "if (kept.size()!=8 || kept.data()[0]!='r') {return 1;}",
    "if (items.data()[80].size()!=7 || pointee[0]!='r') {return 1;}")
stale_relocation=relocated.replace('    char* pointee = raw[80].data();','    std::string* stale = &raw[80];').replace(
    "if (items.data()[80].size()!=7 || pointee[0]!='r') {return 1;}","return (i32)stale->size();")
pointer_slots=preamble+"""fn main(i32 argc, char** argv) -> i32 {
    if (argc < 0 || argc > 200) { return 0; }
    usize count = (usize)argc + 96;
    std::vector<char*> items;
    @items.resize(count) ?? { case void: yield; default: return 0; };
    mut char** raw = @items.data();
    raw[80] = "hello";
    @items.reserve(count+100) ?? { case void: yield; default: return 0; };
    if (items.data()[80][0]!='h' || items.data()[20]!=nullptr) { return 1; }
    @items.resize(50) ?? { case void: yield; default: return 0; };
    return 0;
}
"""
cases=[
 ('modified_owning_partial_truncate',strings,None),
 ('retired_owning_alias',retired_string,('invalidated lifetime','invalid region')),
 ('relocate_modified_owning_elements',relocated,None),
 ('relocation_retires_element_alias',stale_relocation,('invalidated lifetime','invalid region')),
 ('typed_pointer_slots_relocate',pointer_slots,None),
 ('uniform_dynamic_vector',source,None),
 ('uniform_empty_string_vector',source.replace('std::vector<Item>','std::vector<std::string>').replace('mut Item* raw','mut std::string* raw').replace('raw[80].value != 7','raw[80].size() != 0').replace('import <std::memory>;','import <std::memory>;\nimport <std::string>;'),None),
 ('stale_alias',source.replace('    if (raw[80].value != 7) { return 1; }','    Item* stale = &raw[80];\n    @items.clear();\n    return stale->value;'),('invalidated lifetime','invalid region')),
 ('overrun',source.replace('usize count = (usize)argc + 96;','usize count = 96;').replace('raw[80]','raw[96]'),('outside','bounds','live constructed','provably address the start')),
 ('release_with_live_range',source.replace('    if (raw[80].value != 7) { return 1; }','    std::free(raw);'),('destroy','undiscarded','unreleased')),
 ('nonuniform_constructor',source.replace('class Item {','i32 trace;\nclass Item {').replace('fn Item() : this.value = 7 {}','fn Item() : this.value = 7 { trace += 1; }'),('loop did not converge','global','signed arithmetic')),
]
for name,body,diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix='class-range-' + name) as work:
        p=pathlib.Path(work)
        config=p/'cinnabar.yaml'
        config.write_text(manifest)
        (p/'main.cb').write_text(body)
        result=subprocess.run([str(comp),'--batch','build',str(config),'app'],
            text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        binaries=list((p/'.build/checked').rglob('app.exe' if sys.platform=='win32' else 'app'))
        if diagnostics:
            assert result.returncode!=0 and 'CAT1010' in result.stdout, (name,result.stdout)
            assert any(diag in result.stdout for diag in diagnostics), (name,result.stdout)
            assert not binaries, (name,binaries)
        else:
            assert result.returncode==0 and len(binaries)==1, (name,result.stdout)
            for args in [[], ['x']*40]:
                assert subprocess.run([str(binaries[0]),*args],timeout=10).returncode==0,name
            if name=='uniform_dynamic_vector':
                config.write_text(manifest.replace('proofs: true','proofs: false'))
                unchecked=subprocess.run([str(comp),'--batch','build',str(config),'app'],
                    text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
                assert unchecked.returncode==0,unchecked.stdout
                assert subprocess.run([str(binaries[0])],timeout=10).returncode==0,name
        print(name,'PASS',flush=True)
