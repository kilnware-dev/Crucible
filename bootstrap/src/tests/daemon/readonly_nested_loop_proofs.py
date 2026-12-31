"""Compose branchy read-only calls inside induction without losing checks."""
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
    type: executable
    entry: main.cb
'''
preamble='''fn contains_z(char* text, usize length) -> bool {
    for (usize index = 0; index < length; ++index) {
        if (text[index] == 'z') { return true; }
    }
    return false;
}
'''
source=preamble+'''fn main(i32 argc, char** argv) -> i32 {
    char* text = "'''+('a'*96)+'''";
    usize count = 0;
    for (usize index = 0; index < 200; ++index) {
        if (contains_z(text, 96)) { return 1; }
        ++count;
    }
    if (count != 200) { return 2; }
    return 0;
}
'''
write_after_limit = """fn change(mut char* text, usize index) -> bool {
    if (index < 100) { return false; }
    text[index] = 'z';
    return false;
}
fn main(i32 argc, char** argv) -> i32 {
    mut char[100] text;
    for (usize index = 0; index < 200; ++index) {
        if (change(&text[0], index)) { return 1; }
    }
    return 0;
}
"""
shifted='''fn shifted_equal(char* text, char* needle, usize position, usize length) -> bool {
    for (usize index = 0; index < length; ++index) {
        if (text[position + index] != needle[index]) { return false; }
    }
    return true;
}
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 0 || argc > 150) { return 0; }
    usize count = (usize)argc + 96;
    usize position = (usize)argc % 8;
    char* text = "'''+('a'*256)+'''";
    char* needle = "'''+('a'*256)+'''";
    if (!shifted_equal(text, needle, position, count)) { return 1; }
    return 0;
}
'''
scaled='''fn wide_equal(u32* text, u32* needle, usize position, usize length) -> bool {
    for (usize index = 0; index < length; ++index) {
        if (text[position + index] != needle[index]) { return false; }
    }
    return true;
}
fn main(i32 argc, char** argv) -> i32 {
    u32[128] left;
    u32[128] right;
    if (!wide_equal(&left[0], &right[0], 1, 96)) {return 1;}
    return 0;
}
'''
cases = [
    ('shifted_range', shifted, None),
    ('shifted_overrun', shifted.replace('position, count)', 'position + 200, count)'),
        ('loop did not converge', 'outside the proven region', 'bounds', 'bytes are proven available')),
    ('scaled_range', scaled, None),
    ('scaled_overrun', scaled.replace('1, 96)', '40, 96)'),
        ('loop did not converge', 'outside the proven region', 'bounds', 'bytes are proven available')),
    ('read_only_nested_scans', source, None),
    ('inner_overrun', source.replace('contains_z(text, 96)','contains_z(text, 98)'),
        ('loop did not converge', 'outside the proven region', 'bounds')),
    ('future_inner_overrun', source.replace('contains_z(text, 96)','contains_z(text, index + 1)'),
        ('loop did not converge', 'outside the proven region', 'bounds')),
    ('branching_helper_write_not_erased', write_after_limit,
        ('loop did not converge', 'outside the proven region', 'bounds')),
]
for name, body, diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix='readonly-nested-loop-' + name) as work:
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
            assert subprocess.run([str(binaries[0])],timeout=10).returncode == 0, name
        print(name, 'PASS', flush=True)
