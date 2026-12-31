"""Finite exact mutex association and actual atomic acquisition witnesses."""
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
    fn associate_mutex(mut u32* word, mut void* object, usize size);
    fn acquire_permission(mut u32* word, u32 observed);
    fn atomic_exchange(mut u32& word, u32 desired, u08 ordering) -> u32;
    fn atomic_store(mut u32& word, u32 desired, u08 ordering);
}
fn try_lock(mut u32& flag) -> bool {
    u32 observed = atomic_exchange(@flag, 1, 1);
    if (observed != 0) { return false; }
    acquire_permission(&flag, observed);
    return true;
}
fn unlock(mut u32& flag) {
    atomic_store(@flag, 0, 2);
}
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
extern "intrinsic" {
    fn abstract_thread_spawn(mut usize* handle, (extern "C" fn(mut void*) -> mut void*)* entry, mut void* context);
    fn abstract_thread_join(usize handle);
    fn abstract_observe_output(mut usize* handle, bool initialized);
}
extern "C" abstract fn pthread_create(mut usize* handle, void* attributes, (extern "C" fn(mut void*) -> mut void*)* entry, mut void* context) -> i32 {
    if (attributes != nullptr) { raise "thread options not supported"; }
    i32 status = pthread_create(handle, attributes, entry, context);
    if (status != 0) { abstract_observe_output(handle, false); return status; }
    abstract_thread_spawn(handle, entry, context);
    return status;
}
extern "C" abstract fn pthread_join(usize handle, mut void** result) -> i32 {
    if (result != nullptr) { raise "thread result not supported"; }
    i32 status = pthread_join(handle, result);
    if (status != 0) { return status; }
    abstract_thread_join(handle);
    return status;
}
#["state": {"operation": "terminate"}]
extern "C" fn abort();
'''
program=r'''class packet {
    mut u32* flag;
    mut i32* value;
};
extern "C" fn worker(mut void* context) -> mut void* {
    mut packet* work = (mut packet*)context;
    mut u32* flag = work->flag;
    mut i32* value = work->value;
    if (!try_lock(@*flag)) { return nullptr; }
    *value = 7;
    unlock(@*flag);
    return nullptr;
}
fn main(i32 argc, char** argv) -> i32 {
    u32 flag = 0;
    i32 value = 2;
    associate_mutex(&flag, &value, #sizeof(i32));
    mut packet* work = (mut packet*)malloc(#sizeof(packet));
    if (work == nullptr) { return 0; }
    new packet() @ (work);
    work->flag = &flag;
    work->value = &value;
    usize thread;
    if (pthread_create(&thread, nullptr, &worker, work) != 0) { discard $*work; free(work); return 0; }
    if (try_lock(@flag)) {
        value = 9;
        unlock(@flag);
    }
    if (pthread_join(thread, nullptr) != 0) { abort(); }
    discard $*work;
    free(work);
    return 0;
}
'''
association="    associate_mutex(&flag, &value, #sizeof(i32));"
main=lambda body: bindings+"fn main(i32 argc, char** argv) -> i32 { "+body+" }"
cases={
    "shared_guarded_scalar":(bindings+program,None),
    "duplicate_guard":(bindings+program.replace(association,association+"\n    u32 other = 0; associate_mutex(&other, &value, #sizeof(i32));"),"overlapping or duplicate exclusive mutex association"),
    "unlocked_alias":(bindings+program.replace("    if (try_lock(@flag)) {","    mut i32* alias = &value; *alias = 3;\n    if (try_lock(@flag)) {"),"exclusive mutex permission"),
    "wrong_guard":(main("u32 first = 0; u32 second = 0; i32 a = 1; i32 b = 2; associate_mutex(&first, &a, 4); associate_mutex(&second, &b, 4); u32 old = atomic_exchange(@first, 1, 1); acquire_permission(&second, old); return 0;"),"actual successful atomic acquisition"),
    "unclaimed_lock":(main("u32 guard = 0; i32 data = 1; associate_mutex(&guard, &data, 4); discard atomic_exchange(@guard, 1, 1); return 0;"),"mutex-associated lifetime cannot end"),
    "unlock_without_permission":(main("u32 guard = 0; i32 data = 1; associate_mutex(&guard, &data, 4); unlock(@guard); return 0;"),"held permission"),
    "bad_release_order":(main("u32 guard = 0; i32 data = 1; associate_mutex(&guard, &data, 4); if (try_lock(@guard)) { atomic_store(@guard, 0, 0); } return 0;"),"release store of zero"),
    "child_returns_with_lock":(bindings+program.replace("    unlock(@*flag);",""),"outstanding exclusive mutex permission"),
    "join_while_held":(bindings+program.replace("        unlock(@flag);","        if (pthread_join(thread, nullptr) != 0) { abort(); }\n        unlock(@flag);"),"holding a mutex it may acquire"),
    "cyclic_lock_order":(main("u32 first = 0; u32 second = 0; i32 a = 1; i32 b = 2; associate_mutex(&first, &a, 4); associate_mutex(&second, &b, 4); if (try_lock(@first)) { if (try_lock(@second)) { unlock(@second); } unlock(@first); } if (try_lock(@second)) { if (try_lock(@first)) { unlock(@first); } unlock(@second); } return 0;"),"cyclic lock order"),
}
# Separate source-defined globals, not a global permission table by name:
# explicit binding is established in the checked program before spawning.
global_program=r'''mut u32 gate = 0;
mut i32 protected_value = 2;
mut i32 unrelated = 5;
extern "C" fn worker(mut void* context) -> mut void* {
    if (!try_lock(@gate)) { return nullptr; }
    protected_value = 7;
    unlock(@gate);
    return nullptr;
}
fn main(i32 argc, char** argv) -> i32 {
    associate_mutex(&gate, &protected_value, #sizeof(i32));
    usize first; usize second;
    if (pthread_create(&first, nullptr, &worker, nullptr) != 0) { return 0; }
    if (pthread_create(&second, nullptr, &worker, nullptr) != 0) {
        if (pthread_join(first, nullptr) != 0) { abort(); }
        return 0;
    }
    unrelated = 11;
    if (try_lock(@gate)) {
        protected_value = 9;
        unlock(@gate);
    }
    if (pthread_join(first, nullptr) != 0) { abort(); }
    if (pthread_join(second, nullptr) != 0) { abort(); }
    return unrelated - 11;
}
'''
cases.update({
    "global_shared_two_children":(bindings+global_program,None),
    "global_unbound_child_access":(bindings+global_program.replace("    protected_value = 7;","    unrelated = 7;"),"child global access is outside the initial thread proof slice"),
    "global_unlocked_read":(bindings+global_program.replace("    unrelated = 11;","    discard protected_value;\n    unrelated = 11;"),"exclusive mutex permission"),
    "global_duplicate_association":(bindings+global_program.replace("mut u32 gate = 0;","mut u32 gate = 0; mut u32 another = 0;").replace("    usize first;","    associate_mutex(&another, &protected_value, #sizeof(i32));\n    usize first;"),"overlapping or duplicate exclusive mutex association"),
    "global_tls_not_shared":(bindings+global_program.replace("mut u32 gate = 0;","thread_local mut u32 gate = 0;"),"complete live integral stack or closed-program global object"),
    "global_mixed_lifetime_domain":(bindings+global_program.replace("    associate_mutex(&gate, &protected_value, #sizeof(i32));","    i32 local = 1; associate_mutex(&gate, &local, #sizeof(i32));"),"common stack or closed-program global lifetime domain"),
})
for name,(source,diag) in cases.items():
    if len(sys.argv)>2 and not name.startswith(sys.argv[2]): continue
    with tempfile.TemporaryDirectory(prefix="mutex-permissions-") as directory:
        root=Path(directory);(root/"main.cb").write_text(source);(root/"cinnabar.yaml").write_text(manifest)
        result=subprocess.run([compiler,"--batch","build","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
        output=result.stdout+result.stderr
        if diag:
            assert result.returncode!=0 and diag in output,(name,output)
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

# A separately compiled library is not a closed native-interference proof.
if len(sys.argv)==2 or "global_independent_library".startswith(sys.argv[2]):
    with tempfile.TemporaryDirectory(prefix="mutex-independent-library-") as directory:
        root=Path(directory)
        code=bindings+'''mut u32 gate = 0; mut i32 protected_value = 2;
export fn bind_global() { associate_mutex(&gate, &protected_value, #sizeof(i32)); }
'''
        (root/"main.cb").write_text(code)
        (root/"cinnabar.yaml").write_text(manifest.replace("type: executable","type: static"))
        result=subprocess.run([compiler,"--batch","check","cinnabar.yaml","app"],cwd=root,text=True,capture_output=True,timeout=60)
        output=result.stdout+result.stderr
        assert result.returncode!=0 and ("closed-program global" in output or "independent" in output),(output)
        print("global_independent_library","PASS")
