"""Later guards refine previously allocated byte extents without losing lifetimes."""
import pathlib, subprocess, tempfile, sys
comp=pathlib.Path(sys.argv[1]).resolve()
repo=pathlib.Path(__file__).resolve().parents[4]
platform = "Windows" if sys.platform == "win32" else "Linux"
triple = "x86_64-pc-windows-msvc" if sys.platform == "win32" else "x86_64-unknown-linux-gnu"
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
      - "{(repo / "libs").as_posix()}"
'''
source='''include <std>;
import <std::memory>;
class Item {
    i64 value;
    fn Item(i64 value) : this.value = value {}
}
fn test(usize count) -> i32 {
    if (count < 1 || count > 10) { return 0; }
    mut Item* items = (mut Item*)(std::malloc(count * #sizeof(Item), #alignof(Item)) ?? { case mut void* value: yield value; default: return 0; });
    if (count < 4) {
        std::free(items);
        return 0;
    }
    mut Item& item = new Item(9) @ (items + 3);
    i64 value = item.value;
    discard $item;
    std::free(items);
    return (i32)value - 9;
}
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 0) { return 0; }
    return test((usize)argc);
}
'''
# The extent may be an uncomputed input, ordered by an earlier branch
# against a second input which only receives a concrete bound later.
ordered = '''include <clib>; import <clib>;
fn test(usize count, usize capacity) -> i32 {
    if (count > capacity || capacity > 1000) { return 0; }
    mut char* storage = (mut char*)clib::malloc(capacity);
    if (storage == nullptr) { return 0; }
    if (count > 16) {
        mut char& item = new char('a') @ (storage + 16);
        discard $item;
    }
    clib::free(storage);
    return 0;
}
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 0) { return 0; }
    return test((usize)argc, (usize)argc + 1);
}
'''
# Do not invert even an *exact* wrapping multiplication: the actual
# native allocation has the wrapped machine size, not the mathematical one.
exact_wrapped = '''include <clib>; import <clib>;
fn main(i32 argc, char** argv) -> i32 {
    usize count = 9223372036854775808;
    usize bytes = count * 2;
    mut char* storage = (mut char*)clib::malloc(bytes);
    if (storage == nullptr) { return 0; }
    mut char& item = new char('a') @ (storage);
    discard $item;
    clib::free(storage);
    return 0;
}
'''
cases = [
    ('ordered_extent', ordered, None),
    ('ordered_extent_overrun', ordered.replace('storage + 16', 'storage + 17').replace('(usize)argc + 1', '(usize)argc'),
     ('backing range', 'outside the proven region')),
    ('ordered_extent_double_destroy', ordered.replace("        discard $item;", "        mut char* alias = &item;\n        discard $item;\n        discard $*alias;"),
     ('invalidated lifetime', 'invalid region', 'lifetime has ended')),
    ('exact_wrapped_product_zero', exact_wrapped, ('backing range', 'outside the proven region')),
    ('exact_wrapped_product_nonzero', exact_wrapped.replace('9223372036854775808', '9223372036854775809').replace('@ (storage)', '@ (storage + 2)'),
     ('backing range', 'outside the proven region')),
    ('valid', source, None),
    ('offset_extent', source.replace('count * #sizeof(Item)', '(count + 1) * #sizeof(Item)').replace('items + 3','items + 4'), None),
    ('offset_extent_overrun', source.replace('count * #sizeof(Item)', '(count + 1) * #sizeof(Item)').replace('items + 3','items + 5'), ('backing byte range', 'outside the proven region')),
    ('overrun', source.replace('items + 3','items + 4'), ('backing byte range', 'outside the proven region')),
    ('stale', source.replace('std::free(items);\n    return (i32)value - 9;', 'std::free(items);\n    return (i32)item.value - 9;'), ('invalidated lifetime',)),
    # An unbounded usize product could wrap even though a later guard
    # proves a large operand. That does not prove a large allocation.
    ('wrapped_product', source.replace('if (count < 1 || count > 10)', 'if (count < 1)').replace('return test((usize)argc);', 'return test((usize)argc * 1152921504606846976);'), ('backing byte range', 'outside the proven region')),
]
for name, body, diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix='refined-extent-' + name) as work:
        p = pathlib.Path(work)
        (p/'cinnabar.yaml').write_text(manifest)
        (p/'main.cb').write_text(body)
        result = subprocess.run([str(comp),'--batch','build',str(p/'cinnabar.yaml'),'app'],
            text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        binaries = list((p/'.build/checked').rglob('app.exe' if sys.platform=='win32' else 'app'))
        if diagnostics:
            assert result.returncode != 0 and 'CAT1010' in result.stdout, (name,result.stdout)
            assert any(diag in result.stdout for diag in diagnostics), (name,result.stdout)
            assert not binaries, (name,binaries)
        else:
            assert result.returncode == 0 and len(binaries)==1, (name,result.stdout)
            for arguments in [[], ['a','b','c','d','e'], ['a'] * 20]:
                assert subprocess.run([str(binaries[0]), *arguments],timeout=10).returncode == 0, name
        print(name, 'PASS', flush=True)
