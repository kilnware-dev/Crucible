"""Counted scalar occupancy is distinct from backing bytes and initialization."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[4]
platform = 'Windows' if sys.platform == 'win32' else 'Linux'
triple = 'x86_64-pc-windows-msvc' if sys.platform == 'win32' else 'x86_64-unknown-linux-gnu'
manifest = f'''version: "2026.12"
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
      - "{(repo / 'libs').as_posix()}"
'''
source = '''include <std>; import <std::memory>;
include <clib>; import <clib>;
fn construct(mut char* data, usize count) {
    for (usize index = 0; index < count; ++index) { new char(void) @ (data + index); }
}
fn destroy(mut char* data, usize count) {
    for (usize index = 0; index < count; ++index) { discard $data[index]; }
}
fn exercise(usize count, usize index) -> i32 {
    if (count < 1 || count > 1000 || index >= count) { return 0; }
    mut char* first = (mut char*)(std::malloc(count, #alignof(char)) ?? { case mut void* value: yield value; default: return 0; });
    construct(first, count);
    clib::memset(first, 65, count);
    char value = first[index];
    destroy(first, count);
    std::free(first);
    return (i32)value - 65;
}
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 0) { return 0; }
    return exercise((usize)argc + 100, (usize)argc);
}
'''
copy = source.replace('    char value = first[index];', '''    mut char* second = (mut char*)(std::malloc(count, #alignof(char)) ?? { case mut void* value: yield value; default: destroy(first,count); std::free(first); return 0; });
    construct(second,count);
    clib::memcpy(second,first,count);
    char value = second[index];
    destroy(second,count);
    std::free(second);''')
wide = source.replace('char', 'wchar').replace('wchar** argv', 'char** argv').replace(
    'std::malloc(count, #alignof(wchar))', 'std::malloc(count * #sizeof(wchar), #alignof(wchar))').replace(
    'clib::memset(first, 65, count);', 'clib::memset(first, 0, count * #sizeof(wchar));').replace(
    'wchar value = first[index];', 'wchar value = first[0];').replace(' - 65;', ';')
exact = source[:source.index('fn exercise')] + '''fn main(i32 argc, char** argv) -> i32 {
    mut char* data = (mut char*)(std::malloc(2,#alignof(char)) ?? { case mut void* value: yield value; default: return 0; });
    construct(data,2);
    data[0] = 'a';
    data[1] = 'b';
    char value = data[0];
    destroy(data,2);
    std::free(data);
    return (i32)value - 97;
}
'''
zero = source[:source.index('fn exercise')] + '''fn main(i32 argc, char** argv) -> i32 {
    construct((mut char*)nullptr,0);
    destroy((mut char*)nullptr,0);
    return 0;
}
'''
empty_runtime = source[:source.index('fn exercise')] + '''fn exercise(usize count) -> i32 {
    if (count > 1000) { return 0; }
    mut char* data = (mut char*)clib::malloc(count);
    if (data == nullptr) { return 0; }
    construct(data,count);
    if (count == 0) { clib::free(data); return 0; }
    destroy(data,count);
    clib::free(data);
    return 0;
}
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 1) { return 0; }
    return exercise((usize)argc - 1);
}
'''
tail = source.replace('std::malloc(count,', 'std::malloc(count + 1,').replace(
    '    char value = first[index];', """    char& retained = first[index];
    construct(first + count, 1);
    first[count] = 'B';
    char value = retained;
    destroy(first + count, 1);
    char retained_again = retained;
    if (retained_again != value) { destroy(first,count); std::free(first); return 1; }""")
retired = tail.replace('    char value = retained;', '    char& retired = first[count];\n    char value = retained;').replace(
    '    char retained_again = retained;', '    char retained_again = retired;')
regrown = retired.replace('    char retained_again = retired;', """    construct(first + count, 1);
    first[count] = 'B';
    char retained_again = retired;
    destroy(first + count, 1);""")
partial_fill = tail.replace("    first[count] = 'B';", "    clib::memset(first + count, 66, 1);").replace(
    '    char value = retained;', '    char value = first[count];\n    value = retained;')
uninitialized_tail = tail.replace("    first[count] = 'B';", '    char invalid = first[count];')
uninitialized_gap = tail.replace('    clib::memset(first, 65, count);\n','').replace(
    "    first[count] = 'B';", '    clib::memset(first + count, 66, 1);')
mixed_copy = tail.replace("    first[count] = 'B';", """    char unit = 'B';
    clib::memcpy(first + count, &unit, 1);""").replace(
    '    char value = retained;', '    char value = first[count];\n    value = retained;')
partial_move = tail.replace("    first[count] = 'B';", "    clib::memmove(first + count, first, 1);").replace(
    '    char value = retained;', '    char value = first[count];')
exact_promoted = exact.replace('std::malloc(2,','std::malloc(3,').replace(
    '    char value = data[0];', """    char& retained = data[0];
    construct(data + 2, 1);
    data[2] = 'c';
    destroy(data + 2, 1);
    char value = retained;""")
exact_retired = exact_promoted.replace('    char& retained = data[0];','    char& retained = data[1];').replace(
    '    destroy(data + 2, 1);', '    destroy(data + 1, 2);').replace(
    '    destroy(data,2);','    destroy(data,1);')
wide_tail = tail.replace('char', 'wchar').replace('wchar** argv','char** argv').replace(
    'std::malloc(count + 1, #alignof(wchar))', 'std::malloc((count + 1) * #sizeof(wchar), #alignof(wchar))').replace(
    'clib::memset(first, 65, count);','clib::memset(first, 0, count * #sizeof(wchar));').replace(
    "first[count] = 'B';","first[count] = (wchar)66;").replace('return (i32)value - 65;', 'return (i32)value;')
wide_retired = wide_tail.replace('    wchar value = retained;', '    wchar& retired = first[count];\n    wchar value = retained;').replace(
    '    wchar retained_again = retained;', '    wchar retained_again = retired;')
wide_composed = wide_tail.replace('    first[count] = (wchar)66;', """    mut wchar* suffix = first + count;
    suffix[0] = (wchar)66;""")
checked_addition = source[:source.index('fn exercise')]+"""fn exercise(usize left, usize extra) -> i32 {
    usize required = left + extra;
    if (required < left || required > 1000 || left == 0 || extra == 0) { return 0; }
    mut char* data = (mut char*)(std::malloc(required + 1,#alignof(char)) ?? { case mut void* value: yield value; default: return 0; });
    construct(data,left);
    construct(data + left,extra);
    construct(data + required,1);
    clib::memset(data,65,required+1);
    char value = data[required];
    destroy(data,required+1);
    std::free(data);
    return (i32)value - 65;
}
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 1) { return 0; }
    return exercise((usize)argc,(usize)argc);
}
"""
wrapped_addition = checked_addition.replace('include <std>; import <std::memory>;', 'include <std>; import <std::memory>; import <std::limits>;').replace(
    '    if (required < left || required > 1000 || left == 0 || extra == 0) { return 0; }',
    '    if (required >= left) { return 0; }').replace(
    'return exercise((usize)argc,(usize)argc);','return exercise(usize::max - 1,3);')
caller_extent = source[:source.index('fn exercise')]+"""fn exercise(usize requested, usize actual) -> i32 {
    if (requested == 0 || actual == 0 || requested > 1000 || actual > 1000) { return 0; }
    mut char* data = (mut char*)(std::malloc(actual,#alignof(char)) ?? { case mut void* value: yield value; default: return 0; });
    construct(data, requested);
    destroy(data, requested);
    std::free(data);
    return 0;
}
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 1) { return 0; }
    return exercise((usize)argc,(usize)argc+1);
}
"""
bad_caller_extent = caller_extent.replace('return exercise((usize)argc,(usize)argc+1);','return exercise(3,2);')
same_pointee_fields = source[:source.index('fn exercise')]+"""class aliases {
  public:
    fn aliases(mut char* pointer) : this.first = pointer, this.second = pointer {}
    mut char* first;
    mut char* second;
}
fn exercise(usize count) -> i32 {
    if (count < 1 || count > 1000) { return 0; }
    mut char* storage = (mut char*)(std::malloc(count,#alignof(char)) ?? { case mut void* value: yield value; default: return 0; });
    construct(storage,count);
    clib::memset(storage,65,count);
    aliases both(storage);
    destroy(both.first,count);
    char stale = both.second[0];
    std::free(storage);
    return (i32)stale;
}
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 1) { return 0; }
    return exercise((usize)argc+100);
}
"""
cases = [
    ('disjoint_field_storage_does_not_separate_pointees', same_pointee_fields, ('invalidated lifetime',)),
    ('checked_unsigned_addition_grows_prefix', checked_addition, None),
    ('wrapped_addition_does_not_prove_backing', wrapped_addition, ('backing byte range', 'typed prefix lifetime')),
    ('inferred_extent_valid_caller', caller_extent, None),
    ('inferred_extent_invalid_caller', bad_caller_extent, ('backing byte range',)),
    ('wide_scalar_tail_growth_and_shrink', wide_tail, None),
    ('wide_scalar_retired_suffix_alias', wide_retired, ('invalidated lifetime',)),
    ('wide_scalar_composed_offset', wide_composed, None),
    ('mixed_scalar_partial_copy', mixed_copy, None),
    ('partial_overlapping_allocation_move', partial_move, None),
    ('promoted_exact_alias_survives', exact_promoted, None),
    ('promoted_exact_alias_retired', exact_retired, ('invalidated lifetime',)),
    ('preserve_prefix_across_growth_and_shrink', tail, None),
    ('retired_suffix_alias', retired, ('invalidated lifetime',)),
    ('retired_suffix_after_regrowth', regrown, ('invalidated lifetime',)),
    ('initialize_partial_suffix', partial_fill, None),
    ('uninitialized_grown_tail', uninitialized_tail, ('initialized','initialization')),
    ('tail_write_does_not_initialize_gap', uninitialized_gap, ('initialized','initialization')),
    ('growth_beyond_backing', tail.replace('std::malloc(count + 1,','std::malloc(count,'), ('backing byte range', 'outside the proven region')),
    ('overlap_existing_prefix', tail.replace('construct(first + count, 1);', 'construct(first, 1);'), ('overlaps an existing live typed object',)),
    ('empty_runtime_prefix', empty_runtime, None),
    ('runtime_count', source, None),
    ('complete_copy', copy, None),
    ('wide_scalar_prefix', wide, None),
    ('small_exact_count', exact, None),
    ('zero_trip_null', zero, None),
    ('invalid_backing', source.replace('std::malloc(count,', 'std::malloc(count - 1,'), ('backing byte range',)),
    ('uninitialized_read', source.replace('    clib::memset(first, 65, count);\n', ''), ('initialized', 'initialization')),
    ('partial_discard', source.replace('    destroy(first, count);', '    destroy(first, count - 1);'), ('complete live typed prefix',)),
    ('double_discard', source.replace('    destroy(first, count);', '    destroy(first, count);\n    destroy(first, count);'), ('matching live typed prefix', 'invalidated lifetime')),
    ('release_live_prefix', source.replace('    destroy(first, count);\n', ''), ('destroy all placement-constructed objects',)),
    ('alias_after_discard', source.replace('    char value = first[index];', '    char& value = first[index];'), ('invalidated lifetime',)),
    ('alias_after_reconstruction', source.replace('    char value = first[index];', '    char& value = first[index];').replace(
        '    destroy(first, count);\n    std::free(first);', '    destroy(first, count);\n    construct(first,count);\n    clib::memset(first,65,count);\n    char read = value;\n    destroy(first,count);\n    std::free(first);').replace('return (i32)value - 65;', 'return (i32)read - 65;'), ('invalidated lifetime',)),
    ('unoccupied_tail', source.replace('std::malloc(count,','std::malloc(count+1,').replace('first[index]', 'first[count]'), ('live element of the proved typed prefix',)),
    ('uninitialized_copy', copy.replace('    clib::memset(first, 65, count);\n', ''), ('initialized scalar source lifetimes',)),
]
for name, text, diagnostics in cases:
    with tempfile.TemporaryDirectory(prefix='typed-prefix-' + name) as folder:
        project = pathlib.Path(folder)
        (project / 'cinnabar.yaml').write_text(manifest)
        (project / 'main.cb').write_text(text)
        result = subprocess.run([str(compiler), '--batch', 'build', str(project / 'cinnabar.yaml'), 'app'],
                                cwd=project, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=90)
        binaries = list((project / '.build/checked').rglob('app.exe' if sys.platform == 'win32' else 'app'))
        if diagnostics:
            assert result.returncode != 0 and 'CAT1010' in result.stdout, (name,result.stdout)
            assert any(diag in result.stdout for diag in diagnostics), (name,result.stdout)
            assert not binaries, (name,binaries)
        else:
            assert result.returncode == 0 and len(binaries) == 1, (name,result.stdout)
            assert subprocess.run([str(binaries[0])],timeout=10).returncode == 0, name
        print(name, 'PASS', flush=True)
