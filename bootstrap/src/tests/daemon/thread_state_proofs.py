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
cases={
    "atomic_parent_unmodeled":(atomic_load+source.replace(join,"    discard atomic_load(argc, 4);\n"+join),"foreign effects while a child thread is active"),
    "atomic_child_unmodeled":(atomic_store+source.replace(worker,"    atomic_store(@*pointer, 7, 4);"),"foreign effects are outside the initial child thread proof slice"),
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
    "opaque_parent_call":(source.replace(join,"    discard pthread_create(&thread, nullptr, &worker, &value);\n"+join),"foreign effects while a child thread is active"),
    "unknown_argument_name":(source.replace('"attributes": nullptr','"wrong_name": nullptr'),"unknown foreign contract parameter: wrong_name"),
    "wrong_argument_value":(source.replace('pthread_create(&thread, nullptr,','pthread_create(&thread, &value,'),"requires parameter 'attributes' to be nullptr"),
    "string_status":(source.replace('"success": 0','"success": "0"'),"state result condition must be an actual integral or Boolean value"),
}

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

def build(p):
    return subprocess.run([str(compiler),"--batch","build",str(p/"cinnabar.yaml"),"app"],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=30)

for name,(code,diagnostic) in cases.items():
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
            if name=="joined_write":
                before=hashlib.sha256(artifact.read_bytes()).digest()
                (p/"cinnabar.yaml").write_text(manifest.replace("proofs: true","proofs: false"))
                normal=build(p)
                assert normal.returncode==0,normal.stdout
                assert before==hashlib.sha256(artifact.read_bytes()).digest(),"proof must not change native code"
        print(name,"PASS",flush=True)
