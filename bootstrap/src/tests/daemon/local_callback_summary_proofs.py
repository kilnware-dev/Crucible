"""Reusable exact native callback plans, never unchecked imported claims."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

if not sys.platform.startswith("linux"):
    sys.exit(0)
compiler=Path(sys.argv[1]).resolve()
sys.path.insert(0,str(Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell
manifest='''version: "2026.12"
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
bindings=r"""abstract #memory heap;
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
#["state": {"operation": "spawn", "family": "pthread", "handle": "handle", "entry": "entry", "context": "context", "success": 0, "arguments": {"attributes": nullptr}}]
extern "C" fn pthread_create(mut usize* handle, void* attributes, (extern "C" fn(mut void*) -> mut void*)* entry, mut void* context) -> i32;
#["state": {"operation": "join", "family": "pthread", "handle": "handle", "success": 0, "arguments": {"result": nullptr}}]
extern "C" fn pthread_join(usize handle, void mut** result) -> i32;
#["state": {"operation": "terminate"}]
extern "C" fn abort();
class packet { mut i32* data; };
extern "C" fn worker(mut void* context) -> mut void* {
    mut packet* work = (mut packet*)context;
    mut i32* data = work->data;
    *data = *data + 1;
    return nullptr;
}
fn exercise(i32 number) -> i32 {
    if (number < 0 || number > 10) { return 0; }
    mut i32* data = (mut i32*)malloc(4);
    if (data == nullptr) { return 0; }
    new i32(number) @ (data);
    mut packet* work = (mut packet*)malloc(#sizeof(packet));
    if (work == nullptr) { discard $*data; free(data); return 0; }
    new packet() @ (work);
    work->data = data;
    usize thread;
    if (pthread_create(&thread, nullptr, &worker, work) != 0) {
        discard $*work; free(work); discard $*data; free(data); return 0;
    }
    if (pthread_join(thread, nullptr) != 0) { abort(); }
    i32 result = *data;
    discard $*work; free(work); discard $*data; free(data);
    return result;
}
"""
valid=bindings+r"""fn main(i32 argc, char** argv) -> i32 {
    i32 first = exercise(3);
    if (first != 0 && first != 4) { i32* bad = nullptr; return *bad; }
    i32 second = exercise(8);
    if (second != 0 && second != 9) { i32* bad = nullptr; return *bad; }
    return 0;
}
"""
# First calls can populate the cache; a later mismatched actual context must
# still be rejected at the ordinary field/lifetime operation in the plan.
wrong_graph=valid[:valid.rfind("    return 0;")]+r"""
    mut i32* wrong = (mut i32*)malloc(4);
    if (wrong == nullptr) { return 0; }
    new i32(1) @ (wrong);
    usize thread;
    if (pthread_create(&thread, nullptr, &worker, wrong) == 0) {
        if (pthread_join(thread, nullptr) != 0) { abort(); }
    }
    discard $*wrong; free(wrong);
    return 0;
}
"""
# A wrapper's callback/context/output are actual parameters, not names
# captured from its declaration. Reuse the native transfer plan at a
# separate join call without losing the outstanding handle identity.
wrappers=r"""fn start(mut usize& handle, (extern "C" fn(mut void*) -> mut void*)* callback, mut void* context) -> i32 {
    return pthread_create(&handle, nullptr, callback, context);
}
fn join_thread(usize handle) -> i32 {
    return pthread_join(handle, nullptr);
}
"""
wrapped=wrappers+valid.replace("pthread_create(&thread, nullptr, &worker, work)","@start(thread, &worker, work)").replace("pthread_join(thread, nullptr)","join_thread(thread)")
# Avoid relying on native symbol decoration or a guessed by-reference call
# syntax: the actual mutable reference argument is explicit.
wrapped=wrapped.replace("@start(thread,", "start(@thread,")
wrong_handle=wrapped.replace("join_thread(thread)","join_thread(0)")
wrapped_wrong_graph=wrappers+wrong_graph.replace("pthread_create(&thread, nullptr, &worker, work)","start(@thread, &worker, work)").replace("pthread_create(&thread, nullptr, &worker, wrong)","start(@thread, &worker, wrong)").replace("pthread_join(thread, nullptr)","join_thread(thread)")
# A second ABI returns the native handle itself. The summary must transport
# its owned identity out of the wrapper, preserve it until exact join, and
# never invent a usable handle on native creation failure.
pointer_handle=r"""#["state": {"operation": "spawn", "family": "native_thread", "entry": "entry", "context": "context", "failure": nullptr}]
extern "C" fn create_thread((extern "C" fn(mut void*) -> mut void*)* entry, mut void* context) -> mut void*;
#["state": {"operation": "join", "family": "native_thread", "handle": "handle", "success": 0}]
extern "C" fn wait_thread(mut void* handle) -> i32;
#["state": {"operation": "release", "family": "native_thread", "address": "handle"}]
extern "C" fn close_thread(mut void* handle);
#["state": {"operation": "terminate"}]
extern "C" fn abort();
extern "C" fn worker(mut void* context) -> mut void* { mut i32* value = (mut i32*)context; *value = 7; return nullptr; }
fn start((extern "C" fn(mut void*) -> mut void*)* callback, mut void* context) -> mut void* { return create_thread(callback, context); }
fn join_thread(mut void* handle) -> i32 { return wait_thread(handle); }
fn main(i32 argc, char** argv) -> i32 {
    i32 value = 2;
    mut void* handle = start(&worker, &value);
    if (handle == nullptr) { return 0; }
    if (join_thread(handle) != 0) { abort(); }
    close_thread(handle);
    return value - 7;
}
"""
with tempfile.TemporaryDirectory(prefix="native-callback-summary-") as temp:
    root=Path(temp); (root/"cinnabar.yaml").write_text(manifest); (root/"main.cb").write_text(valid)
    binary=root/".build/checked/app"
    with Shell([str(compiler),"--plain","--no-lsp",str(root/"cinnabar.yaml")],root,30) as shell:
        shell.wait_for(lambda data:b"[app] Build succeeded" in data)
        report=json.loads(next(line for line in shell.command("proofs app").decode().splitlines() if line.startswith("{")))
        stats=report["nativeCallbackSummaries"]
        assert stats["compiled"] == 1 and stats["applications"] >= 2 and stats["elidedOperations"] > 0,stats
        print("exact callback plans",stats,flush=True)
        assert shell.finish().returncode==0
    assert subprocess.run([binary],timeout=10).returncode==0
    digest=hashlib.sha256(binary.read_bytes()).digest()
    (root/"cinnabar.yaml").write_text(manifest.replace("proofs: true","proofs: false"))
    built=subprocess.run([compiler,"--batch","build","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
    assert built.returncode==0,built.stdout+built.stderr
    assert digest==hashlib.sha256(binary.read_bytes()).digest(),"proof plan changed native code"
    (root/"cinnabar.yaml").write_text(manifest); (root/"main.cb").write_text(wrong_graph)
    checked=subprocess.run([compiler,"--batch","check","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
    assert checked.returncode!=0 and "no live constructed 'packet' object" in checked.stdout+checked.stderr,checked.stdout+checked.stderr
    print("callback plan rechecks caller graph role PASS",flush=True)
    (root/"main.cb").write_text(wrapped)
    with Shell([str(compiler),"--plain","--no-lsp",str(root/"cinnabar.yaml")],root,30) as shell:
        shell.wait_for(lambda data:b"[app] Build succeeded" in data)
        report=json.loads(next(line for line in shell.command("proofs app").decode().splitlines() if line.startswith("{")))
        stats=report["threadTransitionSummaries"]
        assert stats["compiled"] == 2 and stats["applications"] >= 4 and stats["elidedOperations"] > 0,stats
        print("parameterized spawn/join plans",stats,flush=True)
        assert shell.finish().returncode==0
    assert subprocess.run([binary],timeout=10).returncode==0
    (root/"main.cb").write_text(wrong_handle)
    checked=subprocess.run([compiler,"--batch","check","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
    assert checked.returncode!=0 and "original handle identity" in checked.stdout+checked.stderr,checked.stdout+checked.stderr
    print("parameterized join rechecks handle identity PASS",flush=True)
    for key,code,diagnostic in (
        ("wrapped_bad_graph",wrapped_wrong_graph,"no live constructed 'packet' object"),
        ("returned_handle",pointer_handle,None),
        ("returned_handle_wrong_join",pointer_handle.replace("join_thread(handle)","join_thread(nullptr)"),"original handle identity"),
        ("returned_handle_early_close",pointer_handle.replace("    if (join_thread(handle)","    close_thread(handle);\n    if (join_thread(handle)"),"foreign effects while a child thread is active"),
        ("returned_handle_unreleased",pointer_handle.replace("    close_thread(handle);", ""),"owned resource unreleased"),
    ):
        (root/"main.cb").write_text(code)
        checked=subprocess.run([compiler,"--batch","check","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
        output=checked.stdout+checked.stderr
        assert (checked.returncode==0 if diagnostic is None else checked.returncode!=0 and diagnostic in output),(key,output)
        print(key,"PASS",flush=True)
