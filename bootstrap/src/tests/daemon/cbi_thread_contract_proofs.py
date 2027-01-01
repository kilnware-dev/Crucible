"""Producer-verified same-process CBI forwarding, never arbitrary metadata."""
from pathlib import Path
import hashlib
import json
import subprocess
import sys
import tempfile

if not sys.platform.startswith("linux"):
    sys.exit(0)
compiler=Path(sys.argv[1]).resolve()
sys.path.insert(0,str(Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell
manifest=r"""version: "2026.12"
default_target: app
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  bridge:
    type: static
    entry: bridge.cb
  app:
    type: executable
    entry: main.cb
"""
api=r"""#["state": {"operation": "spawn", "family": "pthread", "handle": "handle", "entry": "entry", "context": "context", "success": 0, "arguments": {"attributes": nullptr}}]
extern "C" fn pthread_create(mut usize* handle, void* attributes, (extern "C" fn(mut void*) -> mut void*)* entry, mut void* context) -> i32;
#["state": {"operation": "join", "family": "pthread", "handle": "handle", "success": 0, "arguments": {"result": nullptr}}]
extern "C" fn pthread_join(usize handle, void mut** result) -> i32;
export fn start(mut usize& handle, (extern "C" fn(mut void*) -> mut void*)* callback, mut void* context) -> i32 {
    return pthread_create(&handle, nullptr, callback, context);
}
export fn join_thread(usize handle) -> i32 {
    return pthread_join(handle, nullptr);
}
"""
source=r"""include <bridge>;
import <bridge>;
abstract #memory heap;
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
#["state": {"operation": "terminate"}]
extern "C" fn abort();
class packet { mut i32* data; };
extern "C" fn worker(mut void* context) -> mut void* {
    mut packet* work = (mut packet*)context;
    mut i32* data = work->data;
    *data = *data + 1;
    return nullptr;
}
fn main(i32 argc, char** argv) -> i32 {
    mut i32* data = (mut i32*)malloc(4);
    if (data == nullptr) { return 0; }
    new i32(6) @ (data);
    mut packet* work = (mut packet*)malloc(#sizeof(packet));
    if (work == nullptr) { discard $*data; free(data); return 0; }
    new packet() @ (work);
    work->data = data;
    usize thread;
    if (start(@thread, &worker, work) != 0) {
        discard $*work; free(work); discard $*data; free(data); return 0;
    }
    if (join_thread(thread) != 0) { abort(); }
    i32 result = *data;
    discard $*work; free(work); discard $*data; free(data);
    return result - 7;
}
"""
def run(root, command, target):
    return subprocess.run([compiler,"--batch",command,"cinnabar.yaml",target],cwd=root,text=True,capture_output=True,timeout=60)

def pairing(data):
    value=14695981039346656037
    for byte in data: value=((value ^ byte)*1099511628211)&((1<<64)-1)
    return f"{len(data)}:{value}".encode()

with tempfile.TemporaryDirectory(prefix="cbi-thread-proof-") as temp:
    root=Path(temp)
    (root/"cinnabar.yaml").write_text(manifest)
    (root/"bridge.cb").write_text('module bridge { include "api.cb"; import "api.cb"; }')
    (root/"api.cb").write_text(api)
    (root/"main.cb").write_text(source)
    built=run(root,"build","app")
    assert built.returncode==0,built.stdout+built.stderr
    artifact=root/".build/checked/app"
    assert subprocess.run([artifact],timeout=10).returncode==0
    descriptor=root/".build/checked/bridge.cbi"
    archive=root/".build/checked/bridge.a"
    if not archive.exists(): archive=root/".build/checked/libbridge.a"
    original_descriptor=descriptor.read_bytes(); original_archive=archive.read_bytes()
    assert b"STATE-THREAD" not in original_descriptor,"ordinary metadata acquired unchecked thread effects"
    native_digest=hashlib.sha256(artifact.read_bytes()).digest()
    print("same-process producer evidence native PASS",flush=True)
    # Separate producer/consumer processes cannot trust a copied interface.
    # Do not let the workspace automatically rebuild the producer evidence.
    consumer=root/"consumer";consumer.mkdir()
    (consumer/"main.cb").write_text(source)
    consumer_manifest=manifest.replace("""  bridge:
    type: static
    entry: bridge.cb
""", "").replace("    entry: main.cb", "    entry: main.cb\n    library-paths:\n      - "+json.dumps((root/".build/checked").as_posix()))
    (consumer/"cinnabar.yaml").write_text(consumer_manifest)
    checked=run(consumer,"check","app")
    assert checked.returncode!=0,checked.stdout+checked.stderr
    print("prebuilt no producer proof PASS",flush=True)
    # Structurally valid descriptor mutation, and archive mutation with a new
    # pairing hash, never turn a prebuilt artifact into producer evidence.
    descriptor.write_bytes(original_descriptor+b"\n")
    checked=run(consumer,"check","app"); assert checked.returncode!=0,checked.stdout+checked.stderr
    descriptor.write_bytes(original_descriptor)
    altered=original_archive+b"forged archive bytes"
    archive.write_bytes(altered)
    descriptor.write_bytes(original_descriptor.replace(pairing(original_archive),pairing(altered)))
    checked=run(consumer,"check","app");assert checked.returncode!=0,checked.stdout+checked.stderr
    archive.write_bytes(original_archive);descriptor.write_bytes(original_descriptor)
    print("forged descriptor and archive rejected PASS",flush=True)
    # Real producer evidence must not substitute old caller graph/handle
    # facts for new ones on later calls. Each positive/negative invokes the
    # actual workspace producer and consumer within one compiler process.
    for name,code,message in (
        ("wrong_context",source.replace("start(@thread, &worker, work)","start(@thread, &worker, data)"),"no live constructed 'packet' object"),
        ("wrong_handle",source.replace("join_thread(thread)","join_thread(0)"),"original handle identity"),
        ("unchecked_join",source.replace("if (join_thread(thread) != 0) { abort(); }","discard join_thread(thread);"),"exclusive heap context"),
    ):
        negative=root/name;negative.mkdir();(negative/"cinnabar.yaml").write_text(manifest)
        (negative/"bridge.cb").write_text('module bridge { include "api.cb"; import "api.cb"; }')
        (negative/"api.cb").write_text(api);(negative/"main.cb").write_text(code)
        result=run(negative,"build","app")
        assert result.returncode!=0 and message in result.stdout+result.stderr,(name,result.stdout+result.stderr)
        print(name,"PASS",flush=True)
    # The producer and consumer retain ordinary runtime instructions. No
    # embedded proof certificate, check or metadata is emitted into code.
    (root/"cinnabar.yaml").write_text(manifest.replace("proofs: true","proofs: false"))
    result=run(root,"build","app");assert result.returncode==0,result.stdout+result.stderr
    assert hashlib.sha256((root/".build/checked/app").read_bytes()).digest()==native_digest,"proof evidence changed native code"
    print("native code unchanged PASS",flush=True)
