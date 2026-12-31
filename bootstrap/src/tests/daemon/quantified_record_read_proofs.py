"""Quantified read-only typed input elements and nested field-bound byte scans."""
import pathlib, subprocess, tempfile, sys
comp=pathlib.Path(sys.argv[1]).resolve()
manifest='''version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
    tests: false
targets:
  app:
    type: TYPE
    entry: main.cb
'''
preamble='''export class View {
    char* pointer;
    usize count;
    fn View() {}
    fn View(char* pointer, usize count) : this.pointer = pointer, this.count = count {}
    fn contains_z(this) -> bool {
        for (usize index = 0; index < this.count; ++index) {
            if (this.pointer[index] == 'z') { return true; }
        }
        return false;
    }
}
export class Views {
    mut View* pointer;
    usize count;
    fn Views(mut View* pointer, usize count) : this.pointer = pointer, this.count = count {}
}
export fn all_clean(Views views) -> bool {
    if (views.count > 4096) { return false; }
    for (usize index = 0; index < views.count; ++index) {
        View& element = views.pointer[index];
        if (element.contains_z()) { return false; }
    }
    return true;
}
'''
main='''fn main(i32 argc, char** argv) -> i32 {
    mut View[2] items; items[0].pointer = "hello"; items[0].count = 5; items[1].pointer = "world"; items[1].count = 5;
    Views views(&items[0], 2);
    if (!all_clean(views)) { return 1; }
    return 0;
}
'''
cases=[
 ('inferred_nested_typed_read','static',preamble,None),
 ('startup_before_entry','static','const usize limit = 4096;\n'+preamble.replace('views.count > 4096','views.count > limit'),None),
 ('closed_read','executable',preamble+main,None),
 ('closed_missing_element','executable',preamble+main.replace('Views views(&items[0], 2)','Views views(&items[0], 3)'),('outside','bounds','lifetime')),
 ('closed_bad_inner','executable',preamble+main.replace('items[1].count = 5','items[1].count = 7'),('outside','bounds','available')),
 ('after_parameter_write','static',preamble.replace('all_clean(Views views)','all_clean(Views views, mut char* scratch)').replace('    if (views.count > 4096)',"    scratch[0] = 'x';\n    if (views.count > 4096)"),('loop did not converge', 'typed input', 'unchanged incoming memory')),
 ('closed_dangling','executable',preamble+main.replace('mut View[2] items; items[0].pointer = "hello"; items[0].count = 5; items[1].pointer = "world"; items[1].count = 5;\n    Views views(&items[0], 2);','mut View* pointer; { mut View[2] items; items[0].pointer = "hello"; items[0].count = 5; items[1].pointer = "world"; items[1].count = 5; pointer = &items[0]; }\n    Views views(pointer, 2);'),('invalidated lifetime','invalid region')),
]
for name,target,body,diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix='quantified-record-read-' + name) as work:
        p = pathlib.Path(work)
        (p/'cinnabar.yaml').write_text(manifest.replace('TYPE',target))
        (p/'main.cb').write_text(body)
        result = subprocess.run([str(comp),'--batch','build',str(p/'cinnabar.yaml'),'app'],
            text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        binaries = list((p/'.build/checked').rglob('app.exe' if sys.platform=='win32' else 'app'))
        if diagnostics:
            assert result.returncode != 0 and 'CAT1010' in result.stdout, (name,result.stdout)
            assert any(diag in result.stdout for diag in diagnostics), (name,result.stdout)
            assert not binaries, (name,binaries)
        else:
            assert result.returncode == 0, (name,result.stdout)
            if target=='executable':
                assert len(binaries)==1, (name,result.stdout)
                assert subprocess.run([str(binaries[0])],timeout=10).returncode == 0, name
        print(name, 'PASS', flush=True)

# Independent inference must not publish a fabricated standalone CBI
# contract that lets a foreign caller skip the actual typed range checks.
with tempfile.TemporaryDirectory(prefix='quantified-record-import-') as work:
    root = pathlib.Path(work)
    producer=root/'producer'; producer.mkdir()
    (producer/'api.cb').write_text(preamble)
    (producer/'base.cb').write_text('module base { include "api.cb"; import "api.cb"; }')
    (producer/'cinnabar.yaml').write_text(manifest.replace('TYPE','static').replace('app:\n','base:\n').replace('entry: main.cb','entry: base.cb'))
    built=subprocess.run([str(comp),'--batch','build',str(producer/'cinnabar.yaml'),'base'],
        text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
    assert built.returncode==0,built.stdout
    consumer=root/'consumer'; consumer.mkdir()
    (consumer/'main.cb').write_text('include <base>;\nimport <base>;\n'+main.replace('Views views(&items[0], 2)','Views views(&items[0], 3)'))
    library=producer/'.build/checked'
    (consumer/'cinnabar.yaml').write_text(manifest.replace('TYPE','executable').replace('entry: main.cb',
        f'entry: main.cb\n    library-paths:\n      - "{library.as_posix()}"'))
    checked=subprocess.run([str(comp),'--batch','build',str(consumer/'cinnabar.yaml'),'app'],
        text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
    assert checked.returncode!=0 and 'CAT1010' in checked.stdout,checked.stdout
    assert not list((consumer/'.build/checked').rglob('app.exe' if sys.platform=='win32' else 'app'))
    print('imported_missing_element_not_assumed PASS',flush=True)
