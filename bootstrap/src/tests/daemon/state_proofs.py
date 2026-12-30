"""Proof profile establishes resource contracts and rejects missing evidence before emission."""
import hashlib
import json
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell

c=pathlib.Path(sys.argv[1]).resolve()
manifest="""version: "2026.12"
project:
  name: StateProof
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
"""
local_ok="""fn read(i32* p) -> i32 {
    return *p;
}

fn nullable(i32* p) -> i32 {
    if (p == nullptr) { return 0; }
    return read(p);
}

fn main(i32 argc, char** argv) -> i32 {
    i32 value = 7;
    i32* p = &value;
    if (read(p) != 7) { return 1; }
    if (nullable(nullptr) != 0) { return 2; }
    return nullable(p) - 7;
}
"""
malloc='''#[ "state.operation": "acquire" ]
#[ "state.family": "heap" ]
#[ "state.extent": 0 ]
#[ "state.failure": "null" ]
#[ "state.writable": true ]
extern "C" fn malloc(usize size) -> mut void*;
#[ "state.operation": "release" ]
#[ "state.family": "heap" ]
#[ "state.address": 0 ]
#[ "state.failure": "none" ]
extern "C" fn free(mut void* pointer);
'''
cases={
'local_ok':(local_ok,True),
'null_call':('fn read(i32* p) -> i32 { return *p; } fn main(i32 argc, char** argv) -> i32 { return read(nullptr); }',False),
'dead_scope':('fn main(i32 argc, char** argv) -> i32 { i32* p = nullptr; { i32 x = 7; p = &x; } return *p; }',False),
'dead_return':('fn escape() -> i32* { i32 x = 7; return &x; } fn main(i32 argc, char** argv) -> i32 { return *escape(); }',False),
'arena_preserves':('fn main(i32 argc, char** argv) -> i32 { u08[10] backing; backing[0] = 7; u08* first = &backing[0]; backing[1] = 9; return (i32)*first - 7; }',True),
'out_of_bounds':('fn main(i32 argc, char** argv) -> i32 { u08[2] backing; u08* p = &backing[0]; return (i32)p[2]; }',False),
'heap_ok':(malloc+'''fn main(i32 argc, char** argv) -> i32 {
    mut void* storage = malloc(8);
    if (storage == nullptr) { return 0; }
    mut u08* p = (mut u08*)storage;
    *p = 7;
    u08 observed = *p;
    free(storage);
    return (i32)observed - 7;
}''',True),
'heap_dangling':(malloc+'''fn main(i32 argc, char** argv) -> i32 {
    mut void* storage = malloc(8);
    if (storage == nullptr) { return 0; }
    mut u08* p = (mut u08*)storage;
    *p = 7;
    free(storage);
    return (i32)*p;
}''',False),
'heap_leak':(malloc+'''fn main(i32 argc, char** argv) -> i32 {
    mut void* storage = malloc(8);
    if (storage == nullptr) { return 0; }
    return 0;
}''',False),
'heap_double_free':(malloc+'''fn main(i32 argc, char** argv) -> i32 {
    mut void* storage = malloc(8);
    if (storage == nullptr) { return 0; }
    free(storage);
    free(storage);
    return 0;
}''',False),
'heap_transfer':(malloc+'''fn make() -> mut void* { return malloc(8); }
fn main(i32 argc, char** argv) -> i32 {
    mut void* storage = make();
    if (storage == nullptr) { return 0; }
    mut u08* p = (mut u08*)storage;
    *p = 7;
    u08 observed = *p;
    free(storage);
    return (i32)observed - 7;
}''',True)
}
mmap = """#[ "state.operation": "acquire" ]
#[ "state.family": "mapping" ]
#[ "state.extent": 1 ]
#[ "state.failure": "minus_one" ]
#[ "state.writable": true ]
#[ "state.zero_initialized": true ]
#[ "state.argument.0": nullptr ]
#[ "state.argument.2": 3 ]
#[ "state.argument.3": 34 ]
#[ "state.argument.4": -1 ]
#[ "state.argument.5": 0 ]
extern "C" fn mmap(mut void* address, usize length, i32 protection, i32 flags, i32 fd, i64 offset) -> mut void*;
#[ "state.operation": "release" ]
#[ "state.family": "mapping" ]
#[ "state.address": 0 ]
#[ "state.extent": 1 ]
#[ "state.failure": "nonzero" ]
extern "C" fn munmap(mut void* address, usize length) -> discard i32;
#[ "state.operation": "terminate" ]
extern "C" fn abort();
"""
map_body="""fn main(i32 argc, char** argv) -> i32 {
    mut void* storage = mmap(nullptr, 4096, 3, 34, -1, 0);
    if (storage == (mut void*)(i64)-1) { return 0; }
    mut u08* p = (mut u08*)storage;
    p[0] = 7;
    p[4095] = 9;
    u08 observed = p[0];
    if (munmap(storage, 4096) != 0) { abort(); }
    return (i32)observed - 7;
}"""
cases.update({
'mmap_live':(mmap+map_body,True),
'mmap_dangling':(mmap+map_body.replace('return (i32)observed - 7;', 'return (i32)p[0] - 7;'),False),
'mmap_wrong_length':(mmap+map_body.replace('munmap(storage, 4096)','munmap(storage, 4095)'),False),
'mmap_wrong_flags':(mmap+map_body.replace('4096, 3, 34','4096, 3, 50'),False),
'mmap_wrong_family':(malloc+mmap+map_body.replace('munmap(storage, 4096) != 0','false').replace('return (i32)observed - 7;','free(storage); return (i32)observed - 7;'),False),
'alias_disjoint':(malloc+"""fn consume_and_read(mut void* a, u08* b) -> u08 { free(a); return *b; }
fn main(i32 argc, char** argv) -> i32 {
    mut void* a = malloc(8);
    if (a == nullptr) { return 0; }
    mut void* b = malloc(8);
    if (b == nullptr) { free(a); return 0; }
    mut u08* p = (mut u08*)b;
    *p = 7;
    u08 answer = consume_and_read(a,p);
    free(b);
    return (i32)answer - 7;
}""",True),
'alias_same':(malloc+"""fn consume_and_read(mut void* a, u08* b) -> u08 { free(a); return *b; }
fn main(i32 argc, char** argv) -> i32 {
    mut void* a = malloc(8);
    if (a == nullptr) { return 0; }
    mut u08* p = (mut u08*)a;
    *p = 7;
    return (i32)consume_and_read(a,p);
}""",False),
'foreign_unknown':('extern "C" fn rand() -> i32; fn main(i32 argc, char** argv) -> i32 { return rand(); }',False),
'return_union':(malloc+"""fn make() -> mut void* | bool {
    mut void* p = malloc(8);
    if (p == nullptr) { return false; }
    return p;
}
fn main(i32 argc, char** argv) -> i32 {
    mut void* p = make() ?? {
        case mut void* result: yield result;
        case bool: return 0;
    };
    mut u08* bytes = (mut u08*)p;
    *bytes = 7;
    u08 value = *bytes;
    free(p);
    return (i32)value - 7;
}""",True),
})
cases["mmap_unhandled_release"]=(mmap+map_body.replace("{ abort(); }","{ return 1; }"),False)
cases["clearly_bounded_index"]=("""fn lookup(usize index) -> i32 {
    if (index >= 10) { return 0; }
    u08[10] backing;
    for (usize i = 0; i < 10; ++i) { backing[i] = 7; }
    return (i32)backing[index];
}
fn main(i32 argc, char** argv) -> i32 { return lookup(0) - 7; }""",True)
cases["known_function_pointer"]=("""fn read(i32* p) -> i32 { return *p; }
using callback = (fn(i32*) -> i32)*;
fn main(i32 argc, char** argv) -> i32 {
    callback f = &read;
    i32 x = 7;
    return f(&x) - 7;
}""", True)
cases["unknown_function_pointer"]=("""using callback = (fn(i32*) -> i32)*;
fn dynamic_call(callback f, i32* p) -> i32 { return f(p); }
fn main(i32 argc, char** argv) -> i32 { return 0; }""",False)

# Function pointer type is only an ABI, not a proof of the target or its
# effects. Each concrete runtime branch retains its exact code identity.
callback_prefix="""using callback = (fn(i32*) -> i32)*;
fn read(i32* p) -> i32 { return *p; }
fn read_again(i32* p) -> i32 { return *p + 0; }
fn invoke(callback f, i32* p) -> i32 { return f(p); }
"""
cases["callback_concrete_caller"]=(callback_prefix+"""fn main(i32 argc, char** argv) -> i32 {
    i32 value = 7;
    return invoke(&read, &value) - 7;
}""",True)
cases["callback_finite_targets"]=(callback_prefix+"""fn choose(bool second) -> callback {
    if (second) { return &read_again; }
    return &read;
}
fn main(i32 argc, char** argv) -> i32 {
    i32 value = 7;
    return invoke(choose(argc > 1), &value) - 7;
}""",True)
cases["callback_known_nonnull"]=(callback_prefix+"""fn main(i32 argc, char** argv) -> i32 {
    callback f = &read;
    if (f == nullptr) { return read(nullptr); }
    if (f != &read) { return read(nullptr); }
    i32 value = 7;
    return invoke(f, &value) - 7;
}""",True)
cases["callback_null_alternative"]=(callback_prefix+"""fn choose(bool second) -> callback {
    if (second) { return nullptr; }
    return &read;
}
fn main(i32 argc, char** argv) -> i32 {
    i32 value = 7;
    return invoke(choose(argc > 1), &value) - 7;
}""",False)
cases["callback_exported_parameter"]=(callback_prefix.replace("fn invoke(","export fn invoke(")+"""fn main(i32 argc, char** argv) -> i32 {
    i32 value = 7;
    return invoke(&read, &value) - 7;
}""",False)
cases["callback_address_taken_parameter"]=(callback_prefix+"""using invoker = (fn(callback, i32*) -> i32)*;
fn main(i32 argc, char** argv) -> i32 {
    invoker selected = &invoke;
    i32 value = 7;
    return selected(&read, &value) - 7;
}""",False)
cases["callback_invalidating_alternative"]=(malloc+"""using callback = (fn(mut void*) -> void)*;
fn release(mut void* p) { free(p); }
fn keep(mut void* p) {}
fn invoke(callback f, mut void* p) { f(p); }
fn main(i32 argc, char** argv) -> i32 {
    mut void* storage = malloc(4);
    if (storage == nullptr) { return 0; }
    mut u08* first = (mut u08*)storage;
    *first = 7;
    callback f = &keep;
    if (argc > 1) { f = &release; }
    invoke(f, storage);
    u08 observed = *first;
    free(storage);
    return (i32)observed - 7;
}""",False)

cases.update({
    "pointer_difference_same_array": ("fn main(i32 argc, char** argv) -> i32 { i32[3] values; i32* first = &values[0]; i32* end = first + 3; return (i32)(end - first) - 3; }", True),
    "pointer_difference_distinct_arrays": ("fn main(i32 argc, char** argv) -> i32 { i32[2] first; i32[2] second; return (i32)(&first[0] - &second[0]); }", False),
    "pointer_difference_dead_array": ("fn main(i32 argc, char** argv) -> i32 { i32* first; { i32[2] values; first = &values[0]; } return (i32)(first - first); }", False),
})

copy_contract='''#[ "state.operation": "copy" ]
#[ "state.destination": 0 ]
#[ "state.source": 1 ]
#[ "state.extent": 2 ]
#[ "state.overlap": "forbid" ]
extern "C" fn memcpy(mut void* destination, void* source, usize size) -> discard mut void*;
'''
move_contract=copy_contract.replace('"forbid"','"allow"').replace('memcpy','memmove')
copy_pointer=malloc+copy_contract+"""fn main(i32 argc, char** argv) -> i32 {
    mut void* first = malloc(8);
    if (first == nullptr) { return 0; }
    mut void* second = nullptr;
    memcpy((mut void*)&second, (void*)&first, #sizeof(mut void*));
    free(second);
    return 0;
}
"""
cases.update({
    "copy_pointer_provenance":(copy_pointer,True),
    "inferred_copy_wrapper":(copy_pointer.replace("fn main", "fn copy(mut void* destination, void* source, usize size) { memcpy(destination, source, size); }\nfn main").replace("memcpy((mut void*)&second", "copy((mut void*)&second"),True),
    "inferred_copy_wrapper_oob":(copy_pointer.replace("fn main", "fn copy(mut void* destination, void* source, usize size) { memcpy(destination, source, size); }\nfn main").replace("memcpy((mut void*)&second, (void*)&first, #sizeof(mut void*));", "copy((mut void*)&second, (void*)&first, #sizeof(mut void*) + 1);"),False),
    "copy_pointer_double_release":(copy_pointer.replace("free(second);","free(second); free(first);"),False),
    "copy_overlap_rejected":(copy_contract+"""fn main(i32 argc, char** argv) -> i32 {
        u08[3] bytes; bytes[0] = 7; bytes[1] = 9;
        memcpy((mut void*)&bytes[1], (void*)&bytes[0], 2); return 0;
    }""",False),
    "move_bytes_overlap_snapshot":(move_contract+"""fn main(i32 argc, char** argv) -> i32 {
        u08[3] bytes; bytes[0] = 7; bytes[1] = 9;
        memmove((mut void*)&bytes[1], (void*)&bytes[0], 2);
        return (i32)bytes[1] + (i32)bytes[2] - 16;
    }""",True),
    "copy_uninitialized_source":(malloc+copy_contract+"""fn main(i32 argc, char** argv) -> i32 {
        mut void* source = malloc(1);
        if (source == nullptr) { return 0; }
        u08[1] destination;
        memcpy((mut void*)&destination[0], (void*)source, 1);
        free(source);
        return 0;
    }""",False),
    "copy_byte_range_oob":(copy_contract+"""fn main(i32 argc, char** argv) -> i32 {
        u08[2] source; u08[2] destination;
        memcpy((mut void*)&destination[0], (void*)&source[0], 3); return 0;
    }""",False),
})

string_contract='''#[ "state.operation": "read_string" ]
#[ "state.address": 0 ]
#[ "state.result": "length" ]
extern "C" fn strlen(char* text) -> usize;
'''
cases.update({
    "string_literal_decoded_length_guard": (string_contract+"""fn main(i32 argc, char** argv) -> i32 { u08[1] bytes; u08* pointer = &bytes[0]; if (strlen(\"hi\") == 2) { return (i32)pointer[1]; } return 0; }""",False),
    "string_literal_bounds": ("""fn main(i32 argc, char** argv) -> i32 { char* text = \"hi\"; return (i32)text[3]; }""",False),
    "wide_literal_units": ("""fn main(i32 argc, char** argv) -> i32 { wchar* text = L\"hi\"; if (text[0] != (wchar)104 || text[1] != (wchar)105 || text[2] != (wchar)0) { return 1; } return 0; }""",True),
    "wide_literal_bounds": ("""fn main(i32 argc, char** argv) -> i32 { wchar* text = L\"hi\"; return (i32)text[3]; }""",False),
    "string_literal_read": (string_contract+"""fn main(i32 argc, char** argv) -> i32 { return (i32)strlen(\"hello\") - 5; }""",True),
    "string_array_read": (string_contract+"""fn main(i32 argc, char** argv) -> i32 { u08[3] text; text[0] = 65; text[1] = 66; text[2] = 0; return (i32)strlen((char*)&text[0]) - 2; }""",True),
    "string_missing_terminator": (string_contract+"""fn main(i32 argc, char** argv) -> i32 { u08[2] text; text[0] = 65; text[1] = 66; return (i32)strlen((char*)&text[0]); }""",False),
    "string_null": (string_contract+"""fn main(i32 argc, char** argv) -> i32 { return (i32)strlen(nullptr); }""",False),
})

fill_contract='''#[ "state.operation": "fill" ]
#[ "state.destination": 0 ]
#[ "state.value": 1 ]
#[ "state.extent": 2 ]
extern "C" fn memset(mut void* destination, i32 value, usize size) -> discard mut void*;
'''
compare_contract='''#[ "state.operation": "compare_bytes" ]
#[ "state.left": 0 ]
#[ "state.right": 1 ]
#[ "state.extent": 2 ]
extern "C" fn memcmp(void* left, void* right, usize size) -> i32;
'''
cases.update({
    "fill_initialized_bytes": (fill_contract+"""fn main(i32 argc, char** argv) -> i32 { u08[3] bytes; memset((mut void*)&bytes[0], 263, 3); return (i32)bytes[2] - 7; }""",True),
    "fill_oob": (fill_contract+"""fn main(i32 argc, char** argv) -> i32 { u08[2] bytes; memset((mut void*)&bytes[0], 7, 3); return 0; }""",False),
    "compare_equal_filled_ranges": (fill_contract+compare_contract+"""fn main(i32 argc, char** argv) -> i32 { u08[2] first; u08[2] second; memset((mut void*)&first[0], 7, 2); memset((mut void*)&second[0], 7, 2); return memcmp((void*)&first[0], (void*)&second[0], 2); }""",True),
    "compare_known_order": (compare_contract+"""fn main(i32 argc, char** argv) -> i32 { u08[1] first; u08[1] second; first[0] = 7; second[0] = 8; if (memcmp((void*)&first[0], (void*)&second[0], 1) < 0) { return 0; } return 1; }""",True),
    "compare_uninitialized_source": (malloc+compare_contract+"""fn main(i32 argc, char** argv) -> i32 { mut void* storage = malloc(1); if (storage == nullptr) { return 0; } u08[1] bytes; discard memcmp((void*)storage, (void*)&bytes[0], 1); free(storage); return 0; }""",False),
})

cases.update({
    "ieee_nan_comparison": ("""fn main(i32 argc, char** argv) -> i32 { f32 zero = 0; f32 nan = zero / zero; if (nan == nan || !(nan != nan)) { return 1; } return 0; }""",True),
    "float_to_integer_exact": ("""fn main(i32 argc, char** argv) -> i32 { f64 value = -7.5; i32 truncated = (i32)value; return truncated + 7; }""",True),
    "float_to_integer_nan": ("""fn main(i32 argc, char** argv) -> i32 { f32 zero = 0; f32 nan = zero / zero; return (i32)nan; }""",False),
    "float_to_integer_overflow": ("""fn main(i32 argc, char** argv) -> i32 { f64 value = 2147483648; return (i32)value; }""",False),
    "float_symbolic_arithmetic": ("""fn half(f64 number) -> f64 { f64 divisor = 2; return number / divisor; } fn main(i32 argc, char** argv) -> i32 { f64 number = half(8); return (i32)number - 4; }""",True),
})

cases.update({
    "wide_integer_exact_arithmetic": ("""fn main(i32 argc, char** argv) -> i32 { u128 value = (u128)1 << (u128)100; if (value / (u128)2 != ((u128)1 << (u128)99)) { return 1; } return 0; }""",True),
    "wide_unsigned_wrap": ("""fn main(i32 argc, char** argv) -> i32 { u128 maximum = 340282366920938463463374607431768211455; if (maximum + (u128)1 != 0) { return 1; } return 0; }""",True),
    "wide_signed_overflow": ("""fn main(i32 argc, char** argv) -> i32 { i128 maximum = 170141183460469231731687303715884105727; return (i32)(maximum + (i128)1); }""",False),
    "wide_shift_overflow": ("""fn main(i32 argc, char** argv) -> i32 { u128 shift = 128; return (i32)((u128)1 << shift); }""",False),
    "wide_to_float_rounding": ("""fn main(i32 argc, char** argv) -> i32 { u128 large = (u128)1 << (u128)100; u128 half = (u128)1 << (u128)76; f32 next = 1267650751343956853325350043648; if ((f32)(large + half + (u128)1) != next) { return 1; } return 0; }""",True),
})

nullable_malloc=malloc.replace('extern "C" fn free(mut void* pointer);', '#[ "state.null_allowed": true ]\nextern "C" fn free(mut void* pointer);')
resource_field=nullable_malloc+"""class owner {
    mut void* storage;
    fn owner() { this.storage = malloc(8); }
    fn ~owner() { free(this.storage); }
}
fn main(i32 argc, char** argv) -> i32 { owner value; return 0; }
"""
cases.update({
    "trusted_release_null_noop":(nullable_malloc+"fn main(i32 argc, char** argv) -> i32 { free(nullptr); return 0; }",True),
    "trusted_resource_field_transfer":(resource_field,True),
    "trusted_resource_field_leak":(resource_field.replace("free(this.storage);", ""),False),
})

expected={
    "trusted_resource_field_leak":"owned resource unreleased",
    "wide_signed_overflow":"signed arithmetic requires proof",
    "wide_shift_overflow":"shift count is not proved",
    "float_to_integer_nan":"floating to integer conversion is not finite and representable",
    "float_to_integer_overflow":"floating to integer conversion is not finite and representable",
    "fill_oob":"byte range operation is not proved in live accessible storage",
    "compare_uninitialized_source":"initialized",
    "string_missing_terminator":"no proved null terminator",
    "string_literal_decoded_length_guard":"bytes are proven available",
    "string_literal_bounds":"bytes are proven available",
    "wide_literal_bounds":"bytes are proven available",
    "string_null":"proved readable null-terminated",
    "inferred_copy_wrapper_oob":"copy range is not proven live",
    "copy_pointer_double_release":"live resource",
    "copy_overlap_rejected":"overlap",
    "copy_byte_range_oob":"copy range is not proven live",
    "copy_uninitialized_source":"initialized",
    "pointer_difference_distinct_arrays":"common object provenance",
    "pointer_difference_dead_array":"live elements of the same array or object",
    "null_call":"no such proof",
    "dead_scope":"invalidated lifetime",
    "dead_return":"invalidated lifetime",
    "out_of_bounds":"bytes are proven available",
    "heap_dangling":"invalidated lifetime",
    "heap_leak":"owned resource unreleased",
    "heap_double_free":"live resource",
    "mmap_dangling":"invalid region",
    "mmap_wrong_length":"entire original mapped region",
    "mmap_wrong_flags":"requires parameter 'flags' to be 34",
    "mmap_wrong_family":"release requires heap provenance",
    "mmap_unhandled_release":"owned resource unreleased",
    "alias_same":"invalidated lifetime",
    "foreign_unknown":"no trusted state-transition contract",
    "unknown_function_pointer":"indirect call has no proven state-transition contract",
    "callback_null_alternative":"indirect call has no proven state-transition contract",
    "callback_exported_parameter":"indirect call has no proven state-transition contract",
    "callback_address_taken_parameter":"indirect call has no proven state-transition contract",
    "callback_invalidating_alternative":"invalidated lifetime",
}

def build(project):
    return subprocess.run([str(c),"--batch","build",str(project/"cinnabar.yaml"),"app"],
        text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=30)

def binary(project):
    return project / ".build/proof" / ("app.exe" if sys.platform=="win32" else "app")

for name,(source,valid) in cases.items():
    if name.startswith("mmap_") and not sys.platform.startswith("linux"):
        continue # exact POSIX constants apply only to the Linux fixture
    with tempfile.TemporaryDirectory(prefix="state-"+name+"-") as tmp:
        p=pathlib.Path(tmp)
        (p/"cinnabar.yaml").write_text(manifest)
        (p/"main.cb").write_text(source)
        result=build(p)
        if valid:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(binary(p))],timeout=10).returncode==0,name
        else:
            assert result.returncode!=0 and "CAT1010" in result.stdout and expected[name] in result.stdout,(name,result.stdout)
            assert not binary(p).exists(),(name,"failed proof emitted an artifact")
        print(name,"PASS",flush=True)

# The compiler, not these fixture functions, derives and exposes the
# precondition. A normal compilation produces byte-identical native code.
with tempfile.TemporaryDirectory(prefix="state-report-") as tmp:
    p=pathlib.Path(tmp)
    (p/"cinnabar.yaml").write_text(manifest)
    (p/"main.cb").write_text(local_ok)
    with Shell([str(c),"--plain","--no-lsp",str(p/"cinnabar.yaml")],p,30) as shell:
        shell.wait_for(lambda data:b"[app] Build succeeded" in data)
        report=json.loads(next(line for line in shell.command("proofs app").decode().splitlines() if line.startswith("{")))
        functions={f["function"]:f for f in report["functions"]}
        assert report["status"]=="proved"
        assert "requires live readable" in functions["read"]["paths"][0]["requires"][0]
        assert any(not branch["requires"] and "null" in " ".join(branch["conditions"]) for branch in functions["nullable"]["paths"])
        assert any(branch["requires"] and "non-null" in " ".join(branch["conditions"]) for branch in functions["nullable"]["paths"])
        assert "read" in functions["nullable"]["dependencies"]
        assert any(point["operation"]=="Load" and point["phase"]=="after" and point["requirements"] for point in report["points"])
        assert shell.finish().returncode==0
    before=hashlib.sha256(binary(p).read_bytes()).digest()
    (p/"cinnabar.yaml").write_text(manifest.replace("proofs: true","proofs: false"))
    result=build(p)
    assert result.returncode==0,result.stdout
    after=hashlib.sha256(binary(p).read_bytes()).digest()
    assert before==after,"proof profile must not change native code for an unchanged program"
print("PASS revision-owned inferred contracts and byte-identical native code")

# Exercise the actual exported clib declarations, not just stand-alone
# foreign test signatures. The allocator extent is now a checked contract.
provider_source="""include <clib>;
import <clib>;
fn main(i32 argc, char** argv) -> i32 {
    mut u08* storage = (mut u08*)clib::malloc(2);
    if (storage == nullptr) { return 0; }
    for (usize index = 0; index < 2; ++index) { new u08(void) @ (storage + index); }
    storage[1] = 7;
    u08 value = storage[1];
    for (usize index = 0; index < 2; ++index) { discard $storage[index]; }
    clib::free((mut void*)storage);
    clib::free(nullptr);
    return (i32)value - 7;
}
"""
provider=pathlib.Path(__file__).resolve().parents[4]/"libs/clib/main.cb"
provider_manifest=manifest+"  clib:\n    type: interface\n    entry: "+json.dumps(provider.as_posix())+"\n"
alignment_source=provider_source.replace("malloc(2)","malloc(8)").replace("index < 2","index < 8").replace("    storage[1] = 7;\n    u08 value = storage[1];", "    mut i32* word = (mut i32*)(storage + 4);\n    new i32(void) @ (word);\n    *word = 7;\n    i32 value = *word;\n    discard $*word;")
for name,source,valid,diagnostic in (
    ("actual_clib_checked_backing",provider_source,True,None),
    ("actual_clib_placement_exceeds_backing",provider_source.replace("index < 2; ++index) { new", "index < 3; ++index) { new"),False,"exceeds the existing backing region"),
    ("actual_clib_aligned_placement",alignment_source,True,None),
    ("actual_clib_misaligned_placement",alignment_source.replace("storage + 4","storage + 1"),False,"placement lacks proved backing alignment"),
):
    with tempfile.TemporaryDirectory(prefix="state-provider-"+name) as tmp:
        p=pathlib.Path(tmp)
        (p/"cinnabar.yaml").write_text(provider_manifest)
        (p/"main.cb").write_text(source)
        result=build(p)
        if valid:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(binary(p))],timeout=10).returncode==0,name
        else:
            assert result.returncode!=0 and "CAT1010" in result.stdout and diagnostic in result.stdout,(name,result.stdout)
            assert not binary(p).exists(),name
        print(name,"PASS",flush=True)
