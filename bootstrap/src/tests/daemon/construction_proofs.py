"""Placement introduces byte/object lifetimes without runtime initialization."""
import hashlib
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
example = pathlib.Path(__file__).resolve().parents[4] / 'examples/construction-proof'
source = (example / 'main.cb').read_text()
manifest = (example / 'cinnabar.yaml').read_text()


def build(project):
    return subprocess.run([str(compiler), '--batch', 'build', str(project / 'cinnabar.yaml'), 'app'],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)


def executable(project):
    return project / '.build/proof' / ('app.exe' if sys.platform == 'win32' else 'app')


def replace(text, old, new):
    assert old in text, old
    return text.replace(old, new, 1)


def verify(name, text, failure=None, compare_native=False):
    with tempfile.TemporaryDirectory(prefix='placement-' + name + '-') as folder:
        project = pathlib.Path(folder)
        (project / 'main.cb').write_text(text)
        (project / 'cinnabar.yaml').write_text(manifest)
        result = build(project)
        binary = executable(project)
        if failure is None:
            assert result.returncode == 0, (name, result.stdout)
            assert subprocess.run([str(binary), 'a', 'b'], timeout=10).returncode == 0, name
            if compare_native:
                before = hashlib.sha256(binary.read_bytes()).digest()
                (project / 'cinnabar.yaml').write_text(manifest.replace('proofs: true', 'proofs: false'))
                normal = build(project)
                assert normal.returncode == 0, normal.stdout
                assert before == hashlib.sha256(binary.read_bytes()).digest(), 'proof-only ranges changed native code'
        else:
            assert result.returncode != 0 and 'CAT1010' in result.stdout and failure in result.stdout, (name, result.stdout)
            assert not binary.exists(), (name, 'failed state proof emitted an artifact')
        print(name, 'PASS', flush=True)


verify('runtime_range_across_call', source, compare_native=True)
no_guard=replace(source, '  if (bytes == nullptr) {\n    return 0;\n  }\n', '')
verify('missing_null_check', no_guard, 'call to write_byte does not satisfy inferred requirement: indexing a null pointer')
# The callee itself proves a symbolic requirement; the diagnostic must
# highlight the caller, while retaining the internal operation as a label.
with tempfile.TemporaryDirectory(prefix='placement-call-diagnostic-') as folder:
    project=pathlib.Path(folder)
    (project/'main.cb').write_text(no_guard)
    (project/'cinnabar.yaml').write_text(manifest)
    result=build(project)
    line=next(i for i,text in enumerate(no_guard.splitlines(),1) if 'write_byte(bytes, index, (u08)7);' in text)
    assert f'main.cb({line},' in result.stdout and 'requirement originates here' in result.stdout,result.stdout
verify('read_before_write', replace(source, '  write_byte(bytes, index, (u08)7);\n  u08 value = bytes[index];',
    '  u08 value = bytes[index];\n  write_byte(bytes, index, (u08)7);'), 'initialized')
verify('no_index_guard', replace(source, '  if (index >= size) {\n    return 0;\n  }\n', ''), 'pointer offset')
verify('access_after_discard', replace(source, '  u08 value = bytes[index];\n  free_bytes(bytes, size);',
    '  free_bytes(bytes, size);\n  u08 value = bytes[index];'), 'lifetime has ended')
verify('no_construction', replace(source, '  for (usize index = 0; index < size; ++index) {\n    new u08(void) @ (bytes + index);\n  }\n', ''), 'pointer offset')
verify('wrong_discard_extent', replace(source, '  free_bytes(bytes, size);', '  free_bytes(bytes, size - 1);'), 'complete declared byte range')
verify('forgotten_discard', replace(source, '  free_bytes(bytes, size);\n', ''), 'scope exit leaves constructed byte lifetimes undiscarded')
verify('branch_leak', replace(source, '  free_bytes(bytes, size);', '  if (index != 0) { free_bytes(bytes, size); }'), 'constructed byte lifetimes undiscarded')

wrappers = source[:source.index('fn exercise')]
overlay = wrappers + '''fn main(i32 argc, char** argv) -> i32 {
  mut u08* bytes = malloc_bytes(8);
  if (bytes == nullptr) { return 0; }
  mut i32* word = (mut i32*)bytes;
  new i32(void) @ (word);
  *word = 42;
  i32 value = *word;
  discard $*word;
  free_bytes(bytes, 8);
  return value - 42;
}
'''
verify('scalar_overlay', overlay)
verify('initialized_scalar_overlay', replace(overlay, '  new i32(void) @ (word);\n  *word = 42;', '  new i32(42) @ (word);'))
verify('overlay_uninitialized', replace(overlay, '  *word = 42;\n', ''), 'initialized bytes')
verify('overlay_not_constructed', replace(overlay, '  new i32(void) @ (word);\n', ''), 'no live placement-constructed object')
verify('overlay_after_discard', replace(overlay, '  i32 value = *word;\n  discard $*word;', '  discard $*word;\n  i32 value = *word;'), 'no live placement-constructed object')
verify('overlay_not_discarded', replace(overlay, '  discard $*word;\n', ''), 'destroy typed objects before discarding')
verify('overlapping_typed_objects', replace(overlay, '  *word = 42;', '  new i32(void) @ (word);\n  *word = 42;'), 'overlaps an existing live typed object')
verify('undestroyed_overlay', replace(overlay, '  discard $*word;\n  free_bytes(bytes, 8);\n', ''), 'scope exit leaves constructed byte lifetimes undiscarded')
print('PASS construction and discard state transitions', flush=True)
