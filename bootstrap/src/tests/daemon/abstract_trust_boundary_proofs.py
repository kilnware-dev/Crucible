"""Physical memory backing must come from an explicit abstract contract."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = str(Path(sys.argv[1]).resolve())
manifest = '''version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
ordinary = '''extern "C" fn malloc(usize size) -> mut void*;
extern "C" fn free(mut void* storage);
'''
abstract = '''abstract #memory heap;
extern "C" abstract fn malloc(usize size) -> mut void* {
    mut void* storage = malloc(size);
    if (storage == nullptr) { return storage; }
    heap += { storage, size };
    return storage;
}
extern "C" abstract fn free(mut void* storage) {
    free(storage);
    if (storage == nullptr) { return; }
    heap -= storage;
}
'''
range_body = '''fn main(i32 argc, char** argv) -> i32 {
    mut u08* storage = (mut u08*)malloc(1);
    if (storage == nullptr) { return 0; }
    for (usize index = 0; index < 64; ++index) { new u08(void) @ (storage + index); }
    storage[63] = 7;
    i32 value = (i32)storage[63];
    for (usize index = 0; index < 64; ++index) { discard $storage[index]; }
    free((mut void*)storage);
    return value - 7;
}
'''
single_body = '''fn main(i32 argc, char** argv) -> i32 {
    mut u08* storage = (mut u08*)malloc(1);
    if (storage == nullptr) { return 0; }
    new u08(7) @ (storage);
    i32 value = (i32)*storage;
    discard $*storage;
    free(storage);
    return value - 7;
}
'''
# Do not run any invalid fixture, regardless of compiler behavior.
cases = {
    'opaque_wrong_extent': (ordinary + range_body, 'foreign call has no trusted state-transition contract'),
    'opaque_single_construction': (ordinary + single_body, 'foreign call has no trusted state-transition contract'),
    'opaque_result_unused': (ordinary + 'fn main(i32 argc, char** argv) -> i32 { discard malloc(1); return 0; }',
                             'foreign call has no trusted state-transition contract'),
    'abstract_wrong_extent': (abstract + range_body, 'exceeds the existing backing region'),
    'abstract_no_backing': (abstract.replace('heap += { storage, size };', '') + single_body,
                            'explicitly established backing storage'),
    'ordinary_release': (abstract[:abstract.index('extern "C" abstract fn free')] + ordinary[ordinary.index('extern "C" fn free'):] + single_body,
                         'foreign call has no trusted state-transition contract'),
    'abstract_correct_extent': (abstract + range_body.replace('malloc(1)', 'malloc(64)'), None),
    'abstract_single_construction': (abstract + single_body, None),
    'unused_ordinary_declaration': (ordinary + 'fn main(i32 argc, char** argv) -> i32 { return 0; }', None),
}
for name, (source, diagnostic) in cases.items():
    with tempfile.TemporaryDirectory(prefix='abstract-trust-' + name + '-') as folder:
        project = Path(folder)
        (project / 'main.cb').write_text(source)
        (project / 'cinnabar.yaml').write_text(manifest)
        artifact = project / '.build/checked' / ('app.exe' if sys.platform == 'win32' else 'app')
        for command in ('check', 'build'):
            r = subprocess.run([compiler, '--batch', command, 'cinnabar.yaml', 'app'],
                               cwd=project, text=True, capture_output=True, timeout=60)
            if diagnostic:
                assert r.returncode != 0 and 'CAT1010' in r.stdout + r.stderr and diagnostic in r.stdout + r.stderr, (name, command, r)
                assert not artifact.exists(), (name, command)
            else:
                assert r.returncode == 0, (name, command, r)
                if command == 'check':
                    assert not artifact.exists(), name
        if diagnostic is None:
            assert subprocess.run([str(artifact)], timeout=10).returncode == 0, name
        print(name, 'PASS', flush=True)

# Ordinary declarations can exist in a source-only interface; trust is
# required only for an invocation which might affect the execution state.
with tempfile.TemporaryDirectory(prefix='abstract-trust-interface-') as folder:
    project = Path(folder)
    (project / 'cinnabar.yaml').write_text(manifest.replace('type: executable', 'type: interface'))
    (project / 'main.cb').write_text('module api { }\n' + ordinary)
    result = subprocess.run([compiler, '--batch', 'check', 'cinnabar.yaml', 'app'],
                            cwd=project, text=True, capture_output=True, timeout=60)
    assert result.returncode == 0, result
    print('unused_interface_declaration PASS', flush=True)
