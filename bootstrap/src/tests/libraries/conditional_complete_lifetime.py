"""Semantic-only conditional complete-record lifetime witnesses.

The boolean below is not a refcount capability. It selects a path whose caller
must prove real independent placement and destruction authority. No CBI or native
execution is involved. Run with a newly rebuilt compiler, not a baseline binary.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
manifest = '''version: "2026.12"
defaults:
  profile: checked
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  producer:
    type: static
    entry: producer.cb
  app:
    type: executable
    entry: app.cb
'''
record = '''export class Flat {
  public:
    i32 value;
    fn Flat(i32 value) : this.value = value {}
}
export fn end_if(mut Flat* item, bool last) {
    if (last) { discard $*item; }
}
'''
allocator = '''abstract #memory memory;
extern "C" abstract fn malloc(usize size) -> mut void* {
    mut void* ptr = malloc(size);
    if (ptr == nullptr) { return ptr; }
    memory += { ptr, size, 4 };
    return ptr;
}
extern "C" abstract fn free(mut void* ptr) {
    free(ptr);
    if (ptr == nullptr) { return; }
    memory -= ptr;
}
'''
acquire = '''mut Flat* storage = (mut Flat*)malloc(#sizeof(Flat));
if (storage == nullptr) { return 0; }
new Flat(7) @ (storage);
'''

def main(body):
    return 'fn main(i32 argc, char** argv) -> i32 {\n' + body + '\n}\n'

cases = [
    ('independent-conditional-end', 'producer', record, None),
    ('independent-conditional-end-and-free', 'producer', allocator + record.replace(
        'discard $*item;', 'discard $*item; free(item);'), None),
    ('concrete-placed-object', 'app', allocator + record + main(acquire +
        'end_if(storage, true); free(storage); return 0;'), None),
    ('concrete-unconsumed-branch', 'app', allocator + record + main(acquire +
        'end_if(storage, false); i32 value = storage->value; end_if(storage, true); free(storage); return value;'), None),
    ('concrete-local-not-independent', 'app', record + main(
        'mut Flat object(7); end_if(&object, true); return 0;'), 'CAT1010'),
    ('concrete-null', 'app', record + main('end_if(nullptr, true); return 0;'), 'CAT1010'),
    ('concrete-stale-member', 'app', allocator + record + main(acquire +
        'mut i32* alias = &storage->value; end_if(storage, true); free(storage); return *alias;'), 'CAT1010'),
    ('concrete-double-destruction', 'app', allocator + record + main(acquire +
        'end_if(storage, true); end_if(storage, true); free(storage); return 0;'), 'CAT1010'),
    ('source-only-stale-member-no-actual-caller', 'producer', record.replace('if (last) { discard $*item; }',
        'if (last) { mut i32* alias = &item->value; discard $*item; discard *alias; }'), None),
    ('source-only-stale-member-actual-caller', 'app', allocator + record.replace('if (last) { discard $*item; }',
        'if (last) { mut i32* alias = &item->value; discard $*item; discard *alias; }') + main(acquire +
        'end_if(storage, true); free(storage); return 0;'), 'CAT1010'),
    ('source-only-stale-complete-alias-no-actual-caller', 'producer', record.replace('if (last) { discard $*item; }',
        'if (last) { mut Flat* alias = item; discard $*item; discard alias->value; }'), None),
    ('source-only-stale-complete-alias-actual-caller', 'app', allocator + record.replace('if (last) { discard $*item; }',
        'if (last) { mut Flat* alias = item; discard $*item; discard alias->value; }') + main(acquire +
        'end_if(storage, true); free(storage); return 0;'), 'CAT1010'),
    ('symbolic-nested-caller-path', 'producer', record + """
export class Holder {
  public:
    mut Flat* item;
}
export fn forward_end(mut Holder& holder, bool last) {
    end_if(holder.item, last);
}
""", None),
    ('concrete-duplicate-raw-release', 'app', allocator + record + main(acquire +
        'end_if(storage, true); free(storage); free(storage); return 0;'), 'CAT1010'),
    ('symbolic-distinctness-after-conditional-end', 'producer', record + """
export fn end_then_read(mut Flat* item, mut Flat* other, bool last) -> i32 {
    end_if(item, last);
    return other->value;
}
""", None),
    ('concrete-same-object-alias-after-end', 'app', allocator + record + """
export fn end_then_read(mut Flat* item, mut Flat* other, bool last) -> i32 {
    end_if(item, last);
    return other->value;
}
""" + main(acquire + 'i32 value = end_then_read(storage, storage, true); free(storage); return value;'), 'CAT1010'),
    ('authored-destructor-source-only-no-actual-caller', 'producer', record.replace(
        'fn Flat(i32 value) : this.value = value {}',
        'fn Flat(i32 value) : this.value = value {}\n    fn ~Flat() {}'), None),
    ('authored-destructor-actual-placement', 'app', allocator + record.replace(
        'fn Flat(i32 value) : this.value = value {}',
        'fn Flat(i32 value) : this.value = value {}\n    fn ~Flat() {}') + main(acquire +
        'end_if(storage, true); free(storage); return 0;'), None),
    ('independent-atomic-last-branch', 'producer', allocator + """
extern "intrinsic" {
    template<typename value_t>
    fn atomic_fetch_sub(mut value_t& object, value_t value, u08 ordering) -> value_t;
}
export class Counted {
  public:
    u32 references;
    i32 value;
}
export fn release_if_last(mut Counted* item) {
    mut u32& count = item->references;
    if (atomic_fetch_sub<u32>(@count, 1, (u08)3) == 1) {
        discard $*item;
        free(item);
    }
}
""", None),
]
with tempfile.TemporaryDirectory(prefix='crucible-conditional-complete-lifetime-') as directory:
    root = Path(directory)
    (root / 'cinnabar.yaml').write_text(manifest, encoding='utf-8')
    (root / 'producer.cb').write_text(
        'module producer { include "producer_api.cb"; import "producer_api.cb"; }',
        encoding='utf-8')
    (root / 'producer_api.cb').write_text('export fn unused() {}', encoding='utf-8')
    (root / 'app.cb').write_text(main('return 0;'), encoding='utf-8')
    for name, target, source, expected in cases:
        entry = 'producer_api.cb' if target == 'producer' else 'app.cb'
        (root / entry).write_text(source, encoding='utf-8')
        result = subprocess.run([compiler, '--batch', 'check', 'cinnabar.yaml', target],
                                cwd=root, capture_output=True, text=True, timeout=60)
        output = result.stdout + result.stderr
        print(name, 'exit', result.returncode, flush=True)
        assert (result.returncode == 0 if expected is None else
                result.returncode != 0 and expected in output), (name, output)
