"""Initializer-list views borrow backing storage only for the full expression."""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
manifest = '''version: "2026.12"
project:
  name: ListLifetimeProof
default_target: app
defaults:
  profile: proof
profiles:
  proof:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
scalar = '''fn sum(initializer_list<i32> values) -> i32 {
    return values.data()[0] + values.data()[1];
}
fn main(i32 argc, char** argv) -> i32 {
    return sum({1, 2}) - 3;
}
'''
loop = scalar.replace('    return sum({1, 2}) - 3;', '''    i32 total = 0;
    for (i32 index = 0; index < 3; ++index) {
        total = total + sum({1, 2});
    }
    return total - 9;''')
borrow = '''fn first(initializer_list<i32> values) -> i32* { return values.data(); }
fn main(i32 argc, char** argv) -> i32 {
    return *first({1, 2}) - 1;
}
'''
escape = borrow.replace('    return *first({1, 2}) - 1;', '''    i32* ptr = first({1, 2});
    return *ptr - 1;''')
reused = '''fn observe(initializer_list<i32> values, mut i32*& previous, i32 index) -> i32 {
    if (index == 0) { previous = values.data(); return 0; }
    return *previous - 1;
}
fn main(i32 argc, char** argv) -> i32 {
    i32* previous = nullptr;
    for (i32 index = 0; index < 2; ++index) {
        discard observe({1, 2}, @previous, index);
    }
    return 0;
}
'''
record = '''class number {
    i32 value;
    fn number(i32 value) : this.value = value {}
}
fn sum(initializer_list<number> values) -> i32 {
    return values.data()[0].value + values.data()[1].value;
}
fn main(i32 argc, char** argv) -> i32 {
    return sum({number(1), number(2)}) - 3;
}
'''
record_escape = record[:record.index('fn sum')] + '''fn first(initializer_list<number> values) -> number* { return values.data(); }
fn main(i32 argc, char** argv) -> i32 {
    number* ptr = first({number(1), number(2)});
    return ptr->value - 1;
}
'''
empty = '''fn count(initializer_list<i32> values) -> usize { return values.size(); }
fn main(i32 argc, char** argv) -> i32 {
    initializer_list<i32> empty;
    if (empty.data() != nullptr) { return 1; }
    return (i32)empty.size() + (i32)count({});
}
'''
short_circuit = scalar.replace('    return sum({1, 2}) - 3;', '''    for (i32 index = 0; index < 3; ++index) {
        if (index != 1 && sum({1, 2}) != 3) { return 1; }
    }
    return 0;''')
cases = {
    'scalar_elements': (scalar, None),
    'loop_reevaluates_list': (loop, None),
    'borrow_within_expression': (borrow, None),
    'borrow_after_expression': (escape, 'invalidated lifetime'),
    'stale_alias_after_reevaluation': (reused, 'invalidated lifetime'),
    'structured_elements': (record, None),
    'structured_element_after_expression': (record_escape, 'invalidated lifetime'),
    'structured_element_out_of_bounds': (record.replace('data()[1]', 'data()[2]'), 'outside the proven array'),
    'scalar_element_out_of_bounds': (scalar.replace('data()[1]', 'data()[2]'), 'bytes are proven available'),
    'empty_view': (empty, None),
    'short_circuit_repeated_storage': (short_circuit, None),
}
for name, (source, diagnostic) in cases.items():
    with tempfile.TemporaryDirectory(prefix='list-proof-' + name + '-') as folder:
        project = Path(folder)
        (project / 'main.cb').write_text(source)
        (project / 'cinnabar.yaml').write_text(manifest)
        command = [str(compiler), '--batch', 'build', str(project / 'cinnabar.yaml'), 'app']
        result = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        artifact = project / '.build/proof' / ('app.exe' if sys.platform == 'win32' else 'app')
        if diagnostic:
            assert result.returncode != 0 and 'CAT1010' in result.stdout and diagnostic in result.stdout, (name, result.stdout)
            assert not artifact.exists(), name
        else:
            assert result.returncode == 0, (name, result.stdout)
            assert subprocess.run([str(artifact)], timeout=10).returncode == 0, name
            digest = hashlib.sha256(artifact.read_bytes()).digest()
            (project / 'cinnabar.yaml').write_text(manifest.replace('proofs: true', 'proofs: false'))
            result = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
            assert result.returncode == 0, (name, result.stdout)
            assert hashlib.sha256(artifact.read_bytes()).digest() == digest, (name, 'proof metadata changed native output')
        print(name, 'PASS', flush=True)
