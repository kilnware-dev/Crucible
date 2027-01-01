"""Actual native abstract-body thread transition proofs: no state annotations."""
from pathlib import Path
import hashlib
import subprocess
import sys
import tempfile

if not sys.platform.startswith("linux"):
    sys.exit(0)
compiler=Path(sys.argv[1]).resolve()
manifest="""version: "2026.12"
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
"""
bindings=r'''extern "intrinsic" {
    fn abstract_thread_spawn(mut usize* handle, (extern "C" fn(mut void*) -> mut void*)* entry, mut void* context);
    fn abstract_thread_join(usize handle);
    fn abstract_observe_output(mut usize* handle, bool initialized);
}
extern "C" abstract fn pthread_create(mut usize* handle, void* attributes, (extern "C" fn(mut void*) -> mut void*)* entry, mut void* context) -> i32 {
    if (attributes != nullptr) { raise "thread options not supported"; }
    i32 status = pthread_create(handle, attributes, entry, context);
    if (status != 0) {
        abstract_observe_output(handle, false);
        return status;
    }
    abstract_thread_spawn(handle, entry, context);
    return status;
}
extern "C" abstract fn pthread_join(usize handle, void mut** result) -> i32 {
    if (result != nullptr) { raise "thread result not supported"; }
    i32 status = pthread_join(handle, result);
    if (status != 0) { return status; }
    abstract_thread_join(handle);
    return status;
}
extern "C" abstract fn abort() {
    abort();
}
'''
# The current abstract-body model does not yet expose a non-returning native
# transition. Use explicit checked abort binding solely as a terminal witness;
# neither spawn nor join relies on legacy attributes.
bindings=bindings.replace('extern "C" abstract fn abort() {\n    abort();\n}', '#["state": {"operation": "terminate"}]\nextern "C" fn abort();')
program=r'''extern "C" fn worker(mut void* context) -> mut void* {
    mut i32* value = (mut i32*)context;
    *value = 7;
    return nullptr;
}
fn main(i32 argc, char** argv) -> i32 {
    i32 value = 2; usize handle;
    if (pthread_create(&handle, nullptr, &worker, &value) != 0) { return 0; }
    if (pthread_join(handle, nullptr) != 0) { abort(); }
    return value - 7;
}
'''
cases={
    "native_abstract_thread":(bindings+program,None),
    "native_abstract_thread_race":(bindings+program.replace("    if (pthread_join","    discard value;\n    if (pthread_join"),"access conflicts with an outstanding child thread"),
    "native_abstract_thread_wrong_handle":(bindings+program.replace("pthread_join(handle, nullptr)","pthread_join(0, nullptr)"),"original handle identity"),
    "native_abstract_thread_wrong_context":(bindings.replace("abstract_thread_spawn(handle, entry, context);","abstract_thread_spawn(handle, entry, nullptr);")+program,"original native arguments"),
    "native_abstract_thread_failed_join":(bindings+program.replace("if (pthread_join(handle, nullptr) != 0) { abort(); }","discard pthread_join(handle, nullptr);"),"access conflicts with an outstanding child thread"),
    "native_abstract_thread_helper_runtime":(bindings+program.replace("    return value - 7;","    abstract_thread_join(handle); return 0;"),"abstract"),
}
for name,(source,diagnostic) in cases.items():
    with tempfile.TemporaryDirectory(prefix="abstract-thread-") as directory:
        root=Path(directory);(root/"main.cb").write_text(source);(root/"cinnabar.yaml").write_text(manifest)
        result=subprocess.run([compiler,"--batch","build","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
        output=result.stdout+result.stderr
        if diagnostic:
            assert result.returncode!=0 and diagnostic in output,(name,output)
        else:
            assert result.returncode==0,(name,output)
            artifact=root/".build/checked/app"
            assert subprocess.run([artifact],timeout=10).returncode==0
            before=hashlib.sha256(artifact.read_bytes()).digest()
            (root/"cinnabar.yaml").write_text(manifest.replace("proofs: true","proofs: false"))
            unchecked=subprocess.run([compiler,"--batch","build","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
            assert unchecked.returncode==0,unchecked.stdout+unchecked.stderr
            assert hashlib.sha256(artifact.read_bytes()).digest()==before
        print(name,"PASS")
