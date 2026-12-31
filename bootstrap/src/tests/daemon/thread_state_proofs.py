"""Bounded native pthread state proofs, not a general concurrency guarantee."""
import hashlib
import json
import pathlib
import platform
import subprocess
import sys
import tempfile

if sys.platform=="win32":
    compiler=pathlib.Path(sys.argv[1]).resolve()
    example=pathlib.Path(__file__).resolve().parents[4]/"examples/thread-proof"
    source=(example/"main.cb").read_text()
    manifest=(example/"cinnabar.yaml").read_text()
    libraries=example.parents[1]/"libs"
    if libraries.is_dir():
        manifest += "  windows:\n    type: interface\n    entry: "+json.dumps((libraries/"windows/main.cb").as_posix())+"\n"
        manifest += "  clib:\n    type: interface\n    entry: "+json.dumps((libraries/"clib/main.cb").as_posix())+"\n"
    cases={
        "windows_joined_write":(source,None),
        "windows_thread_id_output":(source.replace("mut void* thread =", "u32 id;\n    mut void* thread =").replace("&value, 0, nullptr)","&value, 0, &id)").replace("// Successful join", "discard id;\n    // Successful join"),None),
        "windows_read_race":(source.replace("// i32 before_join = alias;","i32 before_join = alias;"),"access conflicts with an outstanding child thread"),
        "windows_write_race":(source.replace("// alias = 9;","alias = 9;"),"access conflicts with an outstanding child thread"),
        "windows_close_before_join":(source.replace("if (win32::WaitForSingleObject(thread, win32::INFINITE) != win32::WAIT_OBJECT_0) {\n        clib::abort();\n    }", ""),"foreign effects while a child thread is active"),
        "windows_double_close":(source.replace("// Successful join", "if (win32::CloseHandle(thread) == win32::BOOL::FALSE) { clib::abort(); }\n    // Successful join"),"release requires a live resource, not a null or dangling address"),
        "windows_handle_leak":(source.replace("if (win32::CloseHandle(thread) == win32::BOOL::FALSE) {\n        clib::abort();\n    }", ""),"owned resource unreleased"),
    }
    for name,(code,diagnostic) in cases.items():
        with tempfile.TemporaryDirectory(prefix="thread-proof-"+name+"-") as temp:
            p=pathlib.Path(temp);(p/"main.cb").write_text(code);(p/"cinnabar.yaml").write_text(manifest)
            result=subprocess.run([str(compiler),"--batch","build",str(p/"cinnabar.yaml"),"app"],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
            artifact=p/".build/proof/app.exe"
            if diagnostic:
                assert result.returncode!=0 and "CAT1010" in result.stdout and diagnostic in result.stdout,(name,result.stdout)
                assert not artifact.exists(),name
            else:
                assert result.returncode==0,(name,result.stdout)
                assert subprocess.run([str(artifact)],timeout=10).returncode==0,name
            print(name,"PASS",flush=True)
    sys.exit(0)

if not sys.platform.startswith("linux") or platform.machine().lower() not in ("x86_64", "amd64"):
    sys.exit(0)  # pthread_t is usize on the supported Linux x64 ABI
compiler=pathlib.Path(sys.argv[1]).resolve()
manifest="""version: "2026.12"
project:
  name: ThreadProof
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
source=r"""#["state": {
    "operation": "spawn", "family": "pthread", "handle": "handle",
    "entry": "entry", "context": "context", "success": 0,
    "arguments": {"attributes": nullptr}
}]
extern "C" fn pthread_create(mut usize* handle, void* attributes, (extern "C" fn(mut void*) -> mut void*)* entry, mut void* context) -> i32;
#["state": {
    "operation": "join", "family": "pthread", "handle": "handle",
    "success": 0, "arguments": {"result": nullptr}
}]
extern "C" fn pthread_join(usize handle, mut void** result) -> i32;
#["state": {"operation": "terminate"}]
extern "C" fn abort();
extern "C" fn worker(mut void* context) -> mut void* {
    mut i32* pointer = (mut i32*)context;
    *pointer = 7;
    return nullptr;
}
fn main(i32 argc, char** argv) -> i32 {
    mut i32 value = 2;
    usize thread;
    if (pthread_create(&thread, nullptr, &worker, &value) != 0) { return 0; }
    if (pthread_join(thread, nullptr) != 0) { abort(); }
    return value - 7;
}
"""
spawn="    if (pthread_create(&thread, nullptr, &worker, &value) != 0) { return 0; }"
join="    if (pthread_join(thread, nullptr) != 0) { abort(); }"
worker="    *pointer = 7;"
read_only=source.replace(worker,"    if (*pointer != 2) { return context; }").replace("return value - 7;","return value - 2;")
atomic_load='extern "intrinsic" fn atomic_load(i32& object, u08 ordering) -> i32;\n'
atomic_store='extern "intrinsic" fn atomic_store(mut i32& object, i32 value, u08 ordering);\n'
atomic_source=atomic_load+atomic_store+source.replace(worker,"    atomic_store(@*pointer, 7, 4);").replace("return value - 7;","return 0;")
cases={
    "atomic_disjoint_parent":(atomic_load+source.replace(join,"    discard atomic_load(argc, 4);\n"+join),None),
    "atomic_child_store":(atomic_source,None),
    "atomic_shared_read":(atomic_source.replace(join,"    discard atomic_load(value, 4);\n"+join),None),
    "atomic_shared_write":(atomic_source.replace(join,"    atomic_store(@value, 9, 4);\n"+join),None),
    "atomic_shared_reference_helper":(atomic_source.replace('extern "C" fn worker','fn save(mut i32& location) { atomic_store(@location, 7, 4); }\nextern "C" fn worker').replace("atomic_store(@*pointer, 7, 4);","save(@*pointer);").replace(join,"    save(@value);\n"+join),None),
    "atomic_mixed_parent_read":(atomic_source.replace(join,"    discard value;\n"+join),"mixed atomic and ordinary accesses"),
    "atomic_mixed_parent_write":(atomic_source.replace(join,"    value = 0;\n"+join),"mixed atomic and ordinary accesses"),
    "atomic_mixed_child_read":(atomic_source.replace("atomic_store(@*pointer, 7, 4);","discard *pointer; atomic_store(@*pointer, 7, 4);"),"mixed atomic and ordinary accesses"),
    "atomic_mixed_ordinary_child":(atomic_load+source.replace(join,"    discard atomic_load(value, 4);\n"+join),"mixed atomic and ordinary accesses"),
    "atomic_shared_no_exact_read":(atomic_source.replace(join,"    discard 1 / atomic_load(value, 4);\n"+join),"division requires a proven nonzero divisor"),
    "atomic_child_no_exact_read":(atomic_source.replace("atomic_store(@*pointer, 7, 4);","discard 1 / atomic_load(*pointer, 4);").replace(join,"    atomic_store(@value, 0, 4);\n"+join),"division requires a proven nonzero divisor"),
    "atomic_join_widens":(atomic_source.replace(join,"    atomic_store(@value, 0, 4);\n"+join).replace("return 0;\n}","return 1 / value;\n}"),"division requires a proven nonzero divisor"),
    "atomic_unjoined_lifetime":(atomic_source.replace(join,""),"shared atomic context lifetime cannot end while child is outstanding"),
    "joined_write":(source,None),
    "disjoint_parent_write":(source.replace(join,"    mut i32 other = 10; other = 11;\n"+join).replace("return value - 7;","return value + other - 18;"),None),
    "read_read":(read_only.replace(join,"    i32 before = value;\n"+join).replace("return value - 2;","return value + before - 4;"),None),
    "handle_copy":(source.replace(join,"    usize copy = thread;\n"+join.replace("pthread_join(thread,","pthread_join(copy,")),None),
    "read_during_write":(source.replace(join,"    i32 before = value;\n"+join),"access conflicts with an outstanding child thread"),
    "write_during_read":(read_only.replace(join,"    value = 9;\n"+join),"access conflicts with an outstanding child thread"),
    "write_during_write":(source.replace(join,"    value = 9;\n"+join),"access conflicts with an outstanding child thread"),
    "read_alias_during_write":(source.replace(spawn,"    i32& alias = value;\n"+spawn).replace(join,"    i32 before = alias;\n"+join),"access conflicts with an outstanding child thread"),
    "unchecked_join":(source.replace(join,"    discard pthread_join(thread, nullptr);"),"access conflicts with an outstanding child thread"),
    "scope_exit":(source.replace(join,"").replace("return value - 7;","return 0;"),"access conflicts with an outstanding child thread"),
    "unjoined_null_context":(source.replace(worker,"    ").replace("&value)","nullptr)").replace(join,"").replace("return value - 7;","return 0;"),"normal program exit leaves an unjoined child thread"),
    "double_join":(source.replace(join,join+"\n"+join),"join requires the outstanding thread's original handle identity"),
    "wrong_handle":(source.replace(join,join.replace("pthread_join(thread,","pthread_join(0,")),"join requires the outstanding thread's original handle identity"),
    "opaque_child_call":(source.replace(worker,"    abort();"),"foreign effects are outside the initial child thread proof slice"),
    "overlapping_child_context":(source.replace(join,"    discard pthread_create(&thread, nullptr, &worker, &value);\n"+join),"thread spawn context overlaps an outstanding child's scalar context"),
    "unknown_argument_name":(source.replace('"attributes": nullptr','"wrong_name": nullptr'),"unknown foreign contract parameter: wrong_name"),
    "wrong_argument_value":(source.replace('pthread_create(&thread, nullptr,','pthread_create(&thread, &value,'),"requires parameter 'attributes' to be nullptr"),
    "string_status":(source.replace('"success": 0','"success": "0"'),"state result condition must be an actual integral or Boolean value"),
}

# Children share one region machine. Joining one exact handle does not
# end the interference or ownership obligations of its siblings.
multi_source=source.replace(spawn,"    i32 second = 3; usize sibling;\n"+spawn).replace(join,
    "    if (pthread_create(&sibling, nullptr, &worker, &second) != 0) {\n"+join+"\n        return 0;\n    }\n"+
    join+"\n    if (pthread_join(sibling, nullptr) != 0) { abort(); }").replace("return value - 7;","return value + second - 14;")
multi_cases={
    "multi_child_disjoint":(multi_source,None),
    "multi_child_reverse_join":(multi_source.replace(join+"\n    if (pthread_join(sibling, nullptr) != 0) { abort(); }",
        "    if (pthread_join(sibling, nullptr) != 0) { abort(); }\n"+join),None),
    "multi_child_remaining_race":(multi_source.replace(join+"\n    if (pthread_join(sibling",join+"\n    discard second;\n    if (pthread_join(sibling"),"access conflicts with an outstanding child thread"),
    "multi_child_remaining_unjoined":(multi_source.replace("    if (pthread_join(sibling, nullptr) != 0) { abort(); }","").replace("return value + second - 14;","return 0;"),"access conflicts with an outstanding child thread"),
    "multi_child_handle_mismatch":(multi_source.replace("pthread_join(sibling,","pthread_join(thread,"),"join requires the outstanding thread's original handle identity"),
    "multi_child_same_context":(multi_source.replace("&worker, &second)","&worker, &value)"),"thread spawn context overlaps"),
}
cases.update(multi_cases)

# Portable check-only witness for a foreign spawn ABI that returns its
# pointer handle and also optionally initializes a separate integral ID.
# Runtime behavior of this signature is exercised with CreateThread above.
output_source=r"""#["state": {"operation": "spawn", "family": "native_thread", "entry": "entry", "context": "context", "output": "thread_id", "failure": nullptr}]
extern "C" fn create_thread((extern "C" fn(mut void*) -> mut void*)* entry, mut void* context, mut u32* thread_id) -> mut void*;
#["state": {"operation": "join", "family": "native_thread", "handle": "handle", "success": 0}]
extern "C" fn join_thread(mut void* handle) -> i32;
#["state": {"operation": "release", "family": "native_thread", "address": "handle"}]
extern "C" fn close_thread(mut void* handle);
#["state": {"operation": "terminate"}]
extern "C" fn abort();
extern "C" fn worker(mut void* context) -> mut void* { return nullptr; }
fn main(i32 argc, char** argv) -> i32 {
    u32 value = 2;
    u32 thread_id = 0;
    mut void* thread = create_thread(&worker, &value, &thread_id);
    if (thread == nullptr) { return 0; }
    if (join_thread(thread) != 0) { abort(); }
    close_thread(thread);
    discard thread_id;
    return 0;
}
"""
output_cases={
    "output_success":(output_source,None),
    "optional_null":(output_source.replace("&value, &thread_id)","&value, nullptr)"),None),
    "failed_output":(output_source.replace("if (thread == nullptr) { return 0; }","if (thread == nullptr) { discard thread_id; return 0; }"),"initialized"),
    "aliased_output":(output_source.replace("&value, &thread_id)","&value, &value)"),"distinct from child context"),
    "invalid_lifetime_output":(output_source.replace("u32 thread_id = 0;","mut u32* thread_id = nullptr; { u32 output = 0; thread_id = &output; }").replace("&value, &thread_id)","&value, thread_id)"),"scalar stack storage"),
    "wrong_typed_output":(output_source.replace('"output": "thread_id"','"output": "context"'),"distinct writable integral pointer"),
    "conflicting_output_contract":(output_source.replace('"failure": nullptr','"failure": nullptr, "arguments": {"thread_id": nullptr}'),"modeled thread parameter cannot also have a fixed argument contract"),
}
for name,(code,diagnostic) in output_cases.items():
    with tempfile.TemporaryDirectory(prefix="thread-output-proof-"+name+"-") as temp:
        p=pathlib.Path(temp)
        (p/"main.cb").write_text(code)
        (p/"cinnabar.yaml").write_text(manifest)
        result=subprocess.run([str(compiler),"--batch","check",str(p/"cinnabar.yaml"),"app"],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=30)
        assert (result.returncode==0 if diagnostic is None else result.returncode!=0 and diagnostic in result.stdout),(name,result.stdout)
        print(name,"PASS",flush=True)

# Concrete heap handoff through the native pthread trampoline. The parent
# retains destruction responsibility on spawn failure, and the child retires
# both linked resources on the successful path. No new trusted primitive.
heap_bindings=r"""abstract #memory heap;
extern "C" abstract fn malloc(usize size) -> mut void* {
    mut void* pointer = malloc(size);
    if (pointer == nullptr) { return pointer; }
    heap += { pointer, size, 8 };
    return pointer;
}
extern "C" abstract fn free(mut void* pointer) {
    free(pointer);
    if (pointer == nullptr) { return; }
    heap -= pointer;
}
"""
heap_source=heap_bindings+source[:source.index('extern "C" fn worker')]+r"""
class packet { mut i32* data; };
extern "C" fn worker(mut void* context) -> mut void* {
    mut packet* work = (mut packet*)context;
    mut i32* data = work->data;
    *data = 7;
    discard $*data;
    free(data);
    discard $*work;
    free(context);
    return nullptr;
}
fn main(i32 argc, char** argv) -> i32 {
    mut i32* data = (mut i32*)malloc(4);
    if (data == nullptr) { return 0; }
    new i32(2) @ (data);
    mut packet* work = (mut packet*)malloc(#sizeof(packet));
    if (work == nullptr) { discard $*data; free(data); return 0; }
    new packet() @ (work);
    work->data = data;
    usize thread;
    if (pthread_create(&thread, nullptr, &worker, work) != 0) {
        discard $*work; free(work); discard $*data; free(data); return 0;
    }
    if (pthread_join(thread, nullptr) != 0) { abort(); }
    return 0;
}
"""
heap_borrow=heap_source.replace("    discard $*data;\n    free(data);\n    discard $*work;\n    free(context);\n","").replace("    return 0;\n}","    i32 result = *data; discard $*work; free(work); discard $*data; free(data); return result - 7;\n}")
# The pointer conversion through a void context preserves region provenance.
heap_cases={
    "heap_consumed_graph":(heap_source,None),
    "heap_borrowed_graph":(heap_borrow,None),
    "heap_read_during_handoff":(heap_source.replace("    if (pthread_join", "    discard *data;\n    if (pthread_join"),"exclusive heap context"),
    "heap_write_during_handoff":(heap_source.replace("    if (pthread_join", "    *data = 9;\n    if (pthread_join"),"exclusive heap context"),
    "heap_cast_alias_during_handoff":(heap_source.replace("    if (pthread_join", "    mut void* erased = data; if (erased == (mut void*)data) { discard *((mut i32*)erased); }\n    if (pthread_join"),"exclusive heap context"),
    "heap_lifetime_after_join":(heap_source.replace("    return 0;\n}","    return *data;\n}"),"lifetime"),
    "heap_double_free_after_join":(heap_source.replace("    return 0;\n}","    free(data); return 0;\n}"),"live resource"),
    "heap_unchecked_join":(heap_source.replace("    if (pthread_join(thread, nullptr) != 0) { abort(); }","    discard pthread_join(thread, nullptr);"),"undiscarded"),
    "heap_stack_alias":(heap_source.replace("    work->data = data;", "    i32 outside = 1; work->data = &outside;"),"outside its owned graph"),
    "heap_offset_during_handoff":(heap_source.replace("    if (pthread_join", "    discard (data + 0);\n    if (pthread_join"),"exclusive heap context"),
    "heap_failed_spawn_discards_ownership":(heap_source.replace("discard $*work; free(work); discard $*data; free(data); return 0;","return 0;"),"undiscarded"),
    "heap_child_pointer_escape":(heap_borrow.replace("*data = 7;","*data = 7; i32 local = 8; work->data = &local;"),"escaping provenance"),
    "heap_child_partial_consume":(heap_source.replace("    *data = 7;","    if (*data == 0) { return nullptr; }\n    *data = 7;").replace("new i32(2)","new i32(argc)"),"undiscarded"),
    "heap_global_alias_before_spawn":(heap_source.replace("class packet", "mut i32* outside = nullptr;\nclass packet").replace("    usize thread;", "    outside = data;\n    usize thread;"),"externally reachable alias"),
    "heap_global_alias_after_spawn":(heap_source.replace("class packet", "mut i32* outside = nullptr;\nclass packet").replace("    if (pthread_join", "    outside = data;\n    if (pthread_join"),"externally reachable alias"),
    "heap_callback_escape":(heap_source.replace("    usize thread;","    (extern \"C\" fn(mut void*) -> mut void*)* escaped = &worker;\n    usize thread;"),"live 'packet' object"),
}
cases.update(heap_cases)

# An integral TLS slot has separate lazy initialization per native thread.
# Parent writes stay private, repeated child calls retain the child's own
# values, and child exit does not publish its TLS identity to the parent.
tls_source = source.replace('extern "C" fn worker', 'thread_local mut i32 counter = 0;\nfn increment() { ++counter; }\nextern "C" fn worker')
tls_source = tls_source.replace('    *pointer = 7;', '    if (counter != 0) { *pointer = 10; return nullptr; }\n    increment(); increment();\n    *pointer = counter + 5;')
tls_source = tls_source.replace('    mut i32 value = 2;', '    counter = 4;\n    mut i32 value = 2;')
tls_source = tls_source.replace('    return value - 7;', '    if (counter != 4) { return 1; }\n    return value - 7;')
cases.update({
    "thread_local_scalar":(tls_source,None),
    "thread_local_parent_during_child":(tls_source.replace(join,"    counter = 6;\n"+join).replace("counter != 4","counter != 6"),None),
    "thread_local_shared_global":(tls_source.replace("thread_local mut i32 counter", "mut i32 counter"),"child global access"),
    "thread_local_parent_alias_context":(tls_source.replace("&value)","&counter)"),"scalar stack storage"),
    "thread_local_nontrivial":(tls_source.replace("thread_local mut i32 counter = 0;", "class counter_type { i32 value; };\nthread_local counter_type item;\nthread_local mut i32 counter = 0;").replace("    if (counter != 0)","    discard item.value;\n    if (counter != 0)"),"scalar integral object"),
})

def build(p):
    return subprocess.run([str(compiler),"--batch","build",str(p/"cinnabar.yaml"),"app"],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=30)

for name,(code,diagnostic) in cases.items():
    if len(sys.argv)>2 and not name.startswith(sys.argv[2]): continue
    with tempfile.TemporaryDirectory(prefix="thread-proof-"+name+"-") as temp:
        p=pathlib.Path(temp)
        (p/"main.cb").write_text(code)
        (p/"cinnabar.yaml").write_text(manifest)
        result=build(p)
        artifact=p/".build/proof/app"
        if diagnostic:
            assert result.returncode!=0 and "CAT1010" in result.stdout and diagnostic in result.stdout,(name,result.stdout)
            assert not artifact.exists(),name
        else:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(artifact)],timeout=10).returncode==0,name
            if name in ("joined_write","heap_consumed_graph","heap_borrowed_graph","thread_local_scalar","atomic_shared_write","multi_child_disjoint"):
                before=hashlib.sha256(artifact.read_bytes()).digest()
                (p/"cinnabar.yaml").write_text(manifest.replace("proofs: true","proofs: false"))
                normal=build(p)
                assert normal.returncode==0,normal.stdout
                assert before==hashlib.sha256(artifact.read_bytes()).digest(),"proof must not change native code"
        print(name,"PASS",flush=True)
