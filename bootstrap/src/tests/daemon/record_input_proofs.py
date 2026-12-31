"""Independently checked class input roots and concrete call-site validation."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[4]
manifest = '''version: "2026.12"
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
header = '''class pair {
  public:
    fn pair() {}
    fn pair(i32 value) : this.value = value {}
    fn get(this) -> i32 { return this.value; }
    fn set(mut this, i32 value) { this.value = value; }
    fn empty(this) {}
    i32 value;
};
'''
body = header + '''fn read(pair value) -> i32 { return value.get(); }
fn main(i32 argc, char** argv) -> i32 {
    pair first(7);
    return read(first) - 7;
}
'''
library = '''export class pair {
  public:
    fn pair() {}
    fn pair(i32 value) : this.value = value {}
    fn get(this) -> i32 { return this.value; }
    fn set(mut this, i32 value) { this.value = value; }
    i32 value;
};
export fn read(pair value) -> i32 { return value.get(); }
export fn run() -> i32 {
    pair first(7);
    return read(first) - 7;
}
'''
# The producer is independently verified. An exported by-value parameter
# does not supply an initialized pointer pointee as part of its value.
unsafe_library = '''export class view {
  public:
    fn view() {}
    u08* data;
};
export fn unsafe_read(view value) -> u08 { return value.data[0]; }
export fn bad() -> u08 { view value; return unsafe_read(value); }
'''
# Independent construction of an exported receiver must establish its array
# member's storage and initialization; it is not an unrelated heap region.
array_receiver = '''export class number {
  public:
    fn number() {}
    fn first(this) -> char { return this.units[0]; }
    char[2] units;
}
'''
typed_array = header + """fn read(pair* values) -> i32 { return values[1].get(); }
fn main(i32 argc, char** argv) -> i32 {
    pair[2] values;
    @values[1].set(7);
    return read(&values[0]) - 7;
}
"""
typed_rebase=typed_array.replace('return values[1].get();','pair* next = values + 1; return (next + 1)->get();').replace('pair[2] values','pair[3] values').replace('@values[1]','@values[2]')
typed_bad=typed_array.replace('pair[2] values','pair[1] values').replace('    @values[1].set(7);\n','')
typed_stale=typed_array[:typed_array.index('fn main')]+"""fn main(i32 argc, char** argv) -> i32 {
    pair* pointer;
    { pair[2] values; pointer = &values[0]; }
    return read(pointer);
}
"""
typed_release=header.replace('class pair','export class pair',1)+"""#[ "state.operation": "release" ]
#[ "state.family": "heap" ]
#[ "state.address": 0 ]
#[ "state.failure": "none" ]
extern "C" fn free(mut void* pointer);
export fn bad(mut pair* values) { free((mut void*)(values + 1)); }
"""
cases = [
    ('typed_input_array_element',typed_array,False,None),
    ('typed_input_array_rebase',typed_rebase,False,None),
    ('typed_input_array_missing_element',typed_bad,False,'structured array offset'),
    ('typed_input_array_ended',typed_stale,False,'object lifetime has ended'),
    ('typed_input_element_is_not_owned_backing',typed_release,True,'release requires the original allocation'),
    ('typed_input_element_lifetime_cannot_end',typed_release.replace('free((mut void*)(values + 1));','discard $values[1];'),True,'inferred typed input element'),
    ('typed_input_element_field_is_not_owned_backing',typed_release.replace('(values + 1)','&values[1].value'),True,'release requires the original allocation'),
    ('exported_array_member_construction',array_receiver+'''export fn run() -> i32 { number value; return (i32)value.first(); }
''',True,None),
    ('concrete_array_member_construction',array_receiver.replace('export class','class')+'''fn main(i32 argc, char** argv) -> i32 { number value; return (i32)value.first(); }
''',False,None),
    ('ended_array_receiver',array_receiver.replace('export class','class')+'''fn main(i32 argc, char** argv) -> i32 {
    number* ptr;
    { number value; ptr = &value; }
    return (i32)ptr->first();
}
''',False,'invalidated lifetime'),
    ('by_value_record',body,False,None),
    ('static_record_roots',library,True,None),
    ('static_record_pointer_field',unsafe_library,True,'CAT1010'),
    ('empty_method_null',header+'''fn main(i32 argc, char** argv) -> i32 {
    pair* pointer = nullptr;
    pointer->empty();
    return 0;
}
''',False,'null pointer'),
    ('empty_method_ended',header+'''fn main(i32 argc, char** argv) -> i32 {
    pair* pointer;
    { pair first; pointer = &first; }
    pointer->empty();
    return 0;
}
''',False,'invalidated lifetime'),
    ('same_receiver_alias',header+'''fn main(i32 argc, char** argv) -> i32 {
    pair first(1);
    i32& reference = first.value;
    @first.set(7);
    return reference - 7;
}
''',False,None),
]
for name,source,static,diagnostic in cases:
    with tempfile.TemporaryDirectory(prefix='record-input-'+name) as tmp:
        path=pathlib.Path(tmp)
        if static:
            (path/'main.cb').write_text('module app { include "api.cb"; import "api.cb"; }')
            (path/'api.cb').write_text(source)
        else:
            (path/'main.cb').write_text(source)
        (path/'cinnabar.yaml').write_text(manifest.replace('type: executable','type: static') if static else manifest)
        result=subprocess.run([str(compiler),'--batch','build',str(path/'cinnabar.yaml'),'app'],
                              stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=60)
        if diagnostic:
            assert result.returncode!=0 and diagnostic in result.stdout,(name,result.stdout)
        else:
            assert result.returncode==0,(name,result.stdout)
            if not static:
                artifact=path/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
                assert subprocess.run([str(artifact)],timeout=10).returncode==0,name
        print(name,'PASS',flush=True)
