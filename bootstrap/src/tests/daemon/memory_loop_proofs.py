"""Inductive memory reads require bounded, initialized and live storage."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
provider=Path(__file__).resolve().parents[4]/'libs/clib/main.cb'
manifest='''version: "2026.12"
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
  clib:
    type: interface
    entry: '''+json.dumps(provider.as_posix())+"\n"
array='''fn main(i32 argc, char** argv) -> i32 {
    u08[1000] buffer;
    u32 sum = 0;
    usize index = 0;
    while (index < 1000) {
        sum = sum + (u32)buffer[index];
        ++index;
    }
    return (i32)sum;
}
'''
view='''class byte_view {
    u08* pointer;
    usize count;
    fn byte_view(u08* pointer, usize count) : this.pointer = pointer, this.count = count {}
    fn data(this) -> u08* { return this.pointer; }
    fn size(this) -> usize { return this.count; }
}
fn main(i32 argc, char** argv) -> i32 {
    u08[1000] buffer;
    byte_view view(&buffer[0],1000);
    u32 sum = 0;
    usize index = 0;
    while (index < view.size()) {
        sum = sum + (u32)view.data()[index];
        ++index;
    }
    return (i32)sum;
}
'''
runtime=array.replace('    u32 sum = 0;','    if (argc < 0 || argc > 1000) { return 0; }\n    usize count = (usize)argc;\n    u32 sum = 0;').replace('index < 1000','index < count')
inferred='''fn sum(u08* pointer, usize count) -> u32 {
    u32 value = 0;
    for (usize index = 0; index < count; ++index) { value = value + (u32)pointer[index]; }
    return value;
}
fn main(i32 argc, char** argv) -> i32 {
    u08[1000] buffer;
    return (i32)sum(&buffer[0],1000);
}
'''
transitive='''include <clib>; import <clib>;
fn main(i32 argc, char** argv) -> i32 {
    if (argc < 2) { return 0; }
    usize capacity = (usize)argc + 1000;
    usize initialized = (usize)argc + 800;
    usize length = (usize)argc + 600;
    usize limit = (usize)argc + 400;
    if (initialized > capacity || length > initialized || limit > length) { return 0; }
    mut u08* bytes = (mut u08*)clib::malloc(capacity);
    if (bytes == nullptr) { return 0; }
    for (usize index = 0; index < capacity; ++index) { new u08(void) @ (bytes + index); }
    clib::memset(bytes, 7, initialized);
    u32 sum = 0;
    for (usize index = 0; index < limit; ++index) { sum = sum + (u32)bytes[index]; }
    for (usize index = 0; index < capacity; ++index) { discard $bytes[index]; }
    clib::free(bytes);
    return 0;
}
'''
missing=transitive.replace('usize limit = (usize)argc + 400;','usize limit = initialized + 1;').replace(' || limit > length','')
early_return=array.replace('        sum = sum + (u32)buffer[index];','        if (buffer[index] != 0) { return 0; }\n        if (index == (usize)argc) { return 0; }')
late_invalid=array.replace('        sum = sum + (u32)buffer[index];','        if (index == 999) { return (i32)buffer[1000]; }')
inferred_break=inferred.replace('value = value + (u32)pointer[index];','if (pointer[index] != 0) { return 0; }')
break_loop=array.replace('        sum = sum + (u32)buffer[index];','        if (index == 999) { break; }').replace('    return (i32)sum;','    if (index == 999) { return (i32)buffer[index]; }\n    return 0;')
exit_temp=array.replace('        sum = sum + (u32)buffer[index];','        u08 value = buffer[index];\n        if (index == 999) { return (i32)value; }')
inferred_view=view[:view.index('fn main')]+"""fn read(byte_view view) -> u32 {
    for (usize index = 0; index < view.size(); ++index) {
        if (view.data()[index] != 0) { return 1; }
    }
    return 0;
}
fn main(i32 argc, char** argv) -> i32 {
    u08[1000] buffer;
    byte_view view(&buffer[0],1000);
    return (i32)read(view);
}
"""
view_compare=view[:view.index('fn main')]+"""fn compare(byte_view left, byte_view right) -> i32 {
    usize common = left.size();
    if (common > right.size()) { common = right.size(); }
    for (usize index = 0; index < common; ++index) {
        u08 left_byte = left.data()[index];
        u08 right_byte = right.data()[index];
        if (left_byte < right_byte) { return -1; }
        if (left_byte > right_byte) { return 1; }
    }
    return 0;
}
fn main(i32 argc, char** argv) -> i32 {
    u08[1000] buffer;
    byte_view left(&buffer[0],1000);
    byte_view right(&buffer[0],1000);
    return compare(left,right);
}
"""
nested_loop=array.replace('    while (index < 1000) {\n','    for (usize outer = 0; outer < 2; ++outer) {\n        index = 0;\n        while (index < 1000) {\n').replace('    return (i32)sum;','    }\n    return (i32)sum;')
composed_comparisons=view_compare.replace('fn main(i32 argc, char** argv) -> i32 {',"""fn either(byte_view value, byte_view first, byte_view second) -> bool {
    return compare(value,first) == 0 || compare(value,second) == 0;
}
fn main(i32 argc, char** argv) -> i32 {""").replace('return compare(left,right);','if (!either(left,right,right)) { return 1; }\n    return 0;')
cases={
    'long_initialized_array':(array,None),
    'nested_long_read_loop':(nested_loop,None),
    'long_read_loop_with_side_return':(early_return,None),
    'long_loop_break_with_correlated_followup':(break_loop,None),
    'side_exit_with_iteration_local':(exit_temp,None),
    'inferred_read_loop_with_side_return':(inferred_break,None),
    'inferred_by_value_record_read_range':(inferred_view,None),
    'compare_two_by_value_records':(view_compare,None),
    'composed_symbolic_comparisons':(composed_comparisons,None),
    'comparison_rejects_both_bad_ranges':(view_compare.replace('&buffer[0],1000','&buffer[0],1001'),'loop did not converge'),
    'inferred_by_value_record_bad_caller':(inferred_view.replace('&buffer[0],1000','&buffer[0],1001'),'loop did not converge'),
    'side_return_access_after_unroll_limit':(late_invalid,'access'),
    'inferred_side_return_bad_caller':(inferred_break.replace('&buffer[0],1000','&buffer[0],1001'),'loop did not converge'),
    'long_view_with_reusable_getters':(view,None),
    'runtime_count_bounded_by_array':(runtime,None),
    'inferred_parameter_read_range':(inferred,None),
    'transitive_runtime_initialized_prefix':(transitive,None),
    'one_past_array_after_unroll_limit':(array.replace('index < 1000','index < 1001'),'loop did not converge'),
    'view_exceeds_storage':(view.replace('&buffer[0],1000','&buffer[0],1001'),'loop did not converge'),
    'inferred_requirement_rejects_bad_caller':(inferred.replace('&buffer[0],1000','&buffer[0],1001'),'loop did not converge'),
    'one_past_initialized_prefix':(missing,'loop did not converge'),
    'runtime_count_not_bounded':(runtime.replace(' || argc > 1000',''),'loop did not converge'),
}
for name,(source,diagnostic) in cases.items():
    with tempfile.TemporaryDirectory(prefix='memory-loop-'+name+'-') as tmp:
        project=Path(tmp)
        (project/'main.cb').write_text(source)
        (project/'cinnabar.yaml').write_text(manifest)
        artifact=project/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
        command=[str(compiler),'--batch','build','cinnabar.yaml','app']
        result=subprocess.run(command,cwd=project,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
        if diagnostic:
            assert result.returncode!=0 and 'CAT1010' in result.stdout and diagnostic in result.stdout,(name,result.stdout)
            assert not artifact.exists(),name
        else:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(artifact),'one','two'],timeout=10).returncode==0,name
            digest=hashlib.sha256(artifact.read_bytes()).digest()
            (project/'cinnabar.yaml').write_text(manifest.replace('proofs: true','proofs: false'))
            result=subprocess.run(command,cwd=project,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
            assert result.returncode==0,(name,result.stdout)
            assert digest==hashlib.sha256(artifact.read_bytes()).digest(),(name,'proofs changed emitted code')
        print(name,'PASS',flush=True)
