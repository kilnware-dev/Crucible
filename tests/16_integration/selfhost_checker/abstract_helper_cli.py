"""Verify lexically composed proof-only native helpers in the self-host."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
source = '''abstract #memory heap;
abstract fn require_positive(usize size) {
    if (size == 0) { raise "zero size"; }
}
abstract fn note_allocation(mut void* ptr, usize size) {
    if (ptr == nullptr) { return; }
    heap += { ptr, size };
}
abstract fn note_release(mut void* ptr) {
    if (ptr == nullptr) { return; }
    heap -= ptr;
}
abstract fn nested_allocation(mut void* ptr, usize size) {
    note_allocation(ptr, size);
}
extern "C" abstract fn malloc(usize size) -> mut void* {
    require_positive(size);
    mut void* ptr = malloc(size);
    nested_allocation(ptr, size);
    return ptr;
}
extern "C" abstract fn free(mut void* ptr) {
    free(ptr);
    note_release(ptr);
}
fn main(i32 argc, char** argv) -> i32 {
    mut void* ptr = malloc(4);
    free(ptr);
    return 42;
}
'''

with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)

    def emit(name, text):
        path = root / (name + '.cb')
        path.write_text(text)
        return subprocess.run([compiler, '--emit-llvm', path], cwd=root,
                              capture_output=True, timeout=30)

    valid = emit('valid', source)
    assert valid.returncode == 0 and not valid.stderr, valid
    assert valid.stdout.count(b'declare ') == 2, valid.stdout
    assert valid.stdout.count(b'call ') == 2, valid.stdout
    for name in (b'require_positive', b'note_allocation', b'note_release', b'nested_allocation'):
        assert name not in valid.stdout, valid.stdout
    (root / 'valid.ll').write_bytes(valid.stdout)
    subprocess.run(['llvm-as', 'valid.ll', '-o', 'valid.bc'], cwd=root, check=True, timeout=30)
    subprocess.run(['opt', '-passes=verify', '-disable-output', 'valid.bc'], cwd=root, check=True, timeout=30)
    subprocess.run(['llc', '-filetype=obj', '-relocation-model=pic', 'valid.bc', '-o', 'valid.o'], cwd=root, check=True, timeout=30)
    subprocess.run([os.environ.get('CC', 'cc'), 'valid.o', '-o', 'valid'], cwd=root, check=True, timeout=30)
    assert subprocess.run([root / 'valid'], cwd=root, timeout=10).returncode == 42
    for name, text, diagnostic in (
        ('zero', source.replace('malloc(4)', 'malloc(0)'), b'abstract contract rejected this calling context'),
        ('ordinary', source.replace('mut void* ptr = malloc(4);', 'require_positive(4);\n    mut void* ptr = malloc(4);'), b'abstract contract rejected this calling context'),
        ('double', source.replace('free(ptr);\n    return 42;', 'free(ptr);\n    free(ptr);\n    return 42;'), b'invalid abstract memory transition'),
        ('recursive', source.replace('note_allocation(ptr, size);', 'nested_allocation(ptr, size);'), b'abstract contract rejected this calling context'),
    ):
        result = emit(name, text)
        assert result.returncode == 1 and not result.stdout and diagnostic in result.stderr, result
        print('PASS', name)
    # C linkage is independent of the language namespace; independent
    # contracts for the same native symbol must not silently coexist.
    duplicate = emit('duplicate', 'namespace A { extern "C" abstract fn abs(i32 v) -> i32 { return abs(v); } } '
                     'namespace B { extern "C" abstract fn abs(i32 v) -> i32 { return abs(v); } } '
                     'fn main(i32 argc, char** argv) -> i32 { return A::abs(42); }')
    assert duplicate.returncode == 1 and not duplicate.stdout and b'duplicate function definition' in duplicate.stderr, duplicate
    print('PASS namespaced native symbol collision rejected')
    print('PASS nested proof-only native helper, branch effects, native execution and no helper symbols')
