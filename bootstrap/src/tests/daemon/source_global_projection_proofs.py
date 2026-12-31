"""One final source-owned global identity; no producer native slot.

Tiny static/source consumers are linked and checked, never executed.
"""
from pathlib import Path
import json
import os
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve(strict=True)
manifest="""version: "2026.12"
default_target: app
defaults:
  profile: checked
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  producer:
    type: static
    entry: producer.cb
  wrapper:
    type: static
    entry: wrapper.cb
  app:
    type: executable
    entry: main.cb
"""
api="""namespace global_demo {
    extern "intrinsic" {
        template<typename value_t> fn atomic_load(value_t& object, u08 ordering) -> value_t;
        template<typename value_t> fn atomic_store(mut value_t& object, value_t value, u08 ordering);
    }
    using opaque_token = class opaque_token_t*;
    mut u32 count;
    mut opaque_token token;
    export class Box { public: i32 value; }
    thread_local mut Box* pending;
    export fn set_pending(mut Box* item) { pending = item; }
    export fn read_pending() -> mut Box* { return pending; }
    export fn address_of_pending() -> mut Box mut** { return &pending; }
    export fn read_count() -> u32 { return atomic_load<u32>(count, (u08)1); }
    export fn set_count(u32 next) { atomic_store<u32>(@count, next, (u08)2); }
    export fn token_is_null() -> bool { return token == nullptr; }
    export fn address_of_count() -> mut u32* { return &count; }
}
"""
wrapper="""include <producer>; import <producer>;
namespace global_wrapper {
    export fn read() -> u32 { return global_demo::read_count(); }
    export fn address() -> mut u32* { return global_demo::address_of_count(); }
    export fn pending() -> mut global_demo::Box* { return global_demo::read_pending(); }
}
"""
valid="""include <producer>; import <producer>;
include <wrapper>; import <wrapper>;
fn main(i32 argc, char** argv) -> i32 {
    if (global_demo::read_count() != 0 || !global_demo::token_is_null() || global_wrapper::pending() != nullptr) {
        mut i32* bad = nullptr; *bad = 1;
    }
    mut global_demo::Box local;
    local.value = 9;
    global_demo::set_pending(&local);
    mut global_demo::Box* actual = global_wrapper::pending();
    if (actual != &local || actual->value != 9) { mut i32* bad = nullptr; *bad = 1; }
    global_demo::set_pending(nullptr);
    if (global_wrapper::pending() != nullptr) { mut i32* bad = nullptr; *bad = 1; }
    global_demo::set_count(7);
    if (global_wrapper::read() != 7 || global_wrapper::address() != global_demo::address_of_count()) {
        mut i32* bad = nullptr; *bad = 1;
    }
    return 0;
}
"""
def run(root, command, target):
    env=os.environ.copy();env["NO_COLOR"]="1"
    result=subprocess.run([str(compiler),"--batch",command,"cinnabar.yaml",target],cwd=root,
        env=env,stdin=subprocess.DEVNULL,capture_output=True,timeout=90)
    return result.returncode,(result.stdout+result.stderr).decode("utf-8",errors="replace")

def create(root,source,producer_source=api,wrapper_source=wrapper,proofs=True):
    root.mkdir()
    (root/"cinnabar.yaml").write_text(manifest if proofs else manifest.replace("proofs: true","proofs: false"),encoding="utf-8")
    (root/"producer.cb").write_text('module producer { include "api.cb"; import "api.cb"; }',encoding="utf-8")
    (root/"api.cb").write_text(producer_source,encoding="utf-8")
    (root/"wrapper.cb").write_text('module wrapper { include "wrapper_api.cb"; import "wrapper_api.cb"; }',encoding="utf-8")
    (root/"wrapper_api.cb").write_text(wrapper_source,encoding="utf-8")
    (root/"main.cb").write_text(source,encoding="utf-8")

def archive_for(descriptor):
    choices=[descriptor.with_suffix(".lib"),descriptor.with_suffix(".a"),descriptor.parent/("lib"+descriptor.stem+".a")]
    return next(x for x in choices if x.exists())

def prebuilt_consumer(root,library,source):
    root.mkdir();(root/"main.cb").write_text(source,encoding="utf-8")
    consumer_manifest=manifest.replace('  producer:\n    type: static\n    entry: producer.cb\n','').replace('  wrapper:\n    type: static\n    entry: wrapper.cb\n','').replace('    entry: main.cb','    entry: main.cb\n    library-paths:\n      - '+json.dumps(library.as_posix()))
    (root/"cinnabar.yaml").write_text(consumer_manifest,encoding="utf-8")

with tempfile.TemporaryDirectory(prefix="source-global-projection-") as temp:
    root=Path(temp);positive=root/"positive"
    create(positive,valid)
    code,out=run(positive,"build","app")
    assert code==0,(code,out)
    descriptors=list((positive/".build").rglob("producer.cbi"));assert len(descriptors)==1,descriptors
    descriptor=descriptors[0];data=descriptor.read_bytes();archive=archive_for(descriptor).read_bytes()
    assert b"STATE-SOURCE-GLOBALS-1 3" in data and all(name in data for name in (
        b'"global_demo::count"',b'"global_demo::token"',b'"global_demo::pending"')),data
    assert all(symbol not in archive for symbol in (b"producer::storage::global_demo::count",
        b"producer::storage::global_demo::token",b"producer::tls::global_demo::pending"))
    print("actual_source_global_shared_identity_and_atomic_mutation PASS",flush=True)

    # New process: source initializers are re-lowered and checked, not
    # trusted values from an old receipt; archive symbol absence rechecked.
    prebuilt=root/"prebuilt";prebuilt_consumer(prebuilt,descriptor.parent,valid)
    code,out=run(prebuilt,"build","app");assert code==0,(code,out)
    print("durable_prebuilt_source_global_replay PASS",flush=True)

    for name,source,producer_source,wrapper_source,message in [
        ("actual_mutation_observed", valid.replace("global_wrapper::read() != 7","global_wrapper::read() == 7"),api,wrapper,"CAT1010"),
        ("retained_native_producer_reference_rejected",valid,api+'\nexport extern "C" fn native_entry() -> u32 { return global_demo::read_count(); }',wrapper,"CAT1010"),
        ("retained_native_intermediate_reference_rejected",valid,api,wrapper+'\nexport extern "C" fn native_entry() -> u32 { return global_demo::read_count(); }',"CAT1010"),
        ("retained_native_tls_reference_rejected",valid,api+'\nexport extern "C" fn native_tls() -> i32 { if (global_demo::read_pending() == nullptr) { return 0; } return 1; }',wrapper,"CAT1010"),
        ("opaque_native_tls_slot_escape_rejected", """include <producer>; import <producer>;
extern "C" fn retain_pending(mut global_demo::Box mut** slot);
fn main(i32 argc, char** argv) -> i32 {
    retain_pending(global_demo::address_of_pending()); return 0;
}
""",api,wrapper,"foreign call has no trusted state-transition contract"),
        ("stale_tls_pointer_actual_caller_rejected", """include <producer>; import <producer>;
fn main(i32 argc, char** argv) -> i32 {
    { mut global_demo::Box local; local.value = 9; global_demo::set_pending(&local); }
    return global_demo::read_pending()->value;
}
""",api,wrapper,"CAT1010"),
    ]:
        project=root/name;create(project,source,producer_source,wrapper_source)
        code,out=run(project,"build","app");assert code!=0 and message in out,(name,code,out)
        print(name,"PASS",flush=True)

    # A legacy archive actually containing a native storage symbol cannot
    # be relabeled as source-owned by editing its descriptor metadata.
    legacy=root/"legacy";create(legacy,valid,proofs=False)
    code,out=run(legacy,"build","producer");assert code==0,(code,out)
    legacy_desc=list((legacy/".build").rglob("producer.cbi"))[0]
    legacy_bytes=legacy_desc.read_bytes();legacy_archive=archive_for(legacy_desc).read_bytes()
    assert b"producer::storage::global_demo::count" in legacy_archive
    legacy_desc.write_bytes(legacy_bytes+b'\nSTATE-SOURCE-GLOBALS-1 1\n"global_demo::count"\nSTATE-SOURCE-REPLAY-1 1\n')
    forged=root/"forged";prebuilt_consumer(forged,legacy_desc.parent,
        'include <producer>; import <producer>; fn main(i32 argc, char** argv) -> i32 { return (i32)global_demo::read_count(); }')
    code,out=run(forged,"check","app")
    assert code!=0 and "native archive contains a source-owned global storage symbol/reference" in out,(code,out)
    print("forged_source_global_metadata_with_archived_symbol_rejected PASS",flush=True)
    assert b"producer::tls::global_demo::pending" in legacy_archive
    legacy_desc.write_bytes(legacy_bytes+b'\nSTATE-SOURCE-GLOBALS-1 1\n"global_demo::pending"\nSTATE-SOURCE-REPLAY-1 1\n')
    forged_tls=root/"forged_tls";prebuilt_consumer(forged_tls,legacy_desc.parent,
        'include <producer>; import <producer>; fn main(i32 argc, char** argv) -> i32 { if (global_demo::read_pending() == nullptr) { return 0; } return 1; }')
    code,out=run(forged_tls,"check","app")
    assert code!=0 and "native archive contains a source-owned global storage symbol/reference" in out,(code,out)
    print("forged_source_tls_metadata_with_archived_accessor_rejected PASS",flush=True)

# Ordinary exported immutable records use the same one-owner source identity
# only when their actual construction is a nonobservable scalar transition.
record_api="""namespace record_demo {
    export class Writer {
      public:
        fn Writer(u32 input) : this.selector = input {}
        u32 selector;
    }
    export meta const u32 standard_selector = 1;
    export const Writer out(standard_selector);
    export const Writer err((u32)2);
    export fn address_of_out() -> Writer* { return &out; }
    // A later initializer's nontrivial temporary hoists hidden pointer
    // and activity slots to the entry block, before the earlier source
    // initializer ranges. Keep its scalar retained storage ordinary.
    class InitProbe {
      public:
        fn InitProbe(u32 value) : this.value=value {}
        fn ~InitProbe() {}
        u32 value;
    }
    fn observe_probe(InitProbe& value) -> u32 { return value.value; }
    const u32 producer_probe=observe_probe(InitProbe(17));
}
"""
record_wrapper="""include <producer>; import <producer>;
namespace record_wrapper {
    export fn address_of_out() -> record_demo::Writer* { return record_demo::address_of_out(); }
}
"""
record_main="""include <producer>; import <producer>;
include <wrapper>; import <wrapper>;
class ConsumerInitProbe {
  public:
    fn ConsumerInitProbe(u32 value) : this.value=value {}
    fn ~ConsumerInitProbe() {}
    u32 value;
}
fn observe_consumer_probe(ConsumerInitProbe& value) -> u32 { return value.value; }
const u32 consumer_probe=observe_consumer_probe(ConsumerInitProbe(19));
fn main(i32 argc, char** argv) -> i32 {
    if (consumer_probe != 19 || record_demo::out.selector != 1 || record_demo::err.selector != 2 ||
        record_demo::address_of_out() != &record_demo::out ||
        record_wrapper::address_of_out() != &record_demo::out ||
        &record_demo::out == &record_demo::err) {
        mut i32* bad=nullptr; *bad=1;
    }
    return 0;
}
"""
with tempfile.TemporaryDirectory(prefix="source-record-projection-") as temp:
    root=Path(temp);positive=root/"positive"
    create(positive,record_main,record_api,record_wrapper)
    code,out=run(positive,"build","app");assert code==0,(code,out)
    descriptor=next((positive/".build").rglob("producer.cbi"))
    archive=archive_for(descriptor).read_bytes()
    assert b'STATE-SOURCE-GLOBALS-1 2' in descriptor.read_bytes()
    for name in (b"out",b"err"):
        assert b'"record_demo::'+name+b'"' in descriptor.read_bytes()
        assert b"producer::storage::record_demo::"+name not in archive
    prebuilt=root/"prebuilt";prebuilt_consumer(prebuilt,descriptor.parent,record_main)
    code,out=run(prebuilt,"build","app");assert code==0,(code,out)
    print("exported_immutable_record_one_identity PASS",flush=True)

    for name,source in (
        ("wrong_selector",record_main.replace("out.selector != 1","out.selector == 1")),
        ("readonly_cast",record_main.replace("    return 0;","    mut record_demo::Writer* alias=(mut record_demo::Writer*)&record_demo::out; alias->selector=9; return 0;")),
    ):
        app=root/name;prebuilt_consumer(app,descriptor.parent,source)
        code,out=run(app,"check","app")
        expected="CAT1006: pointer cast cannot remove readonly qualification" if name=="readonly_cast" else "CAT1010"
        assert code!=0 and expected in out,(name,code,out)
        print(name,"PASS",flush=True)

    # A constructor reading or changing unrelated source storage is not a
    # movable initializer, even if its own final value is immutable.
    impure=record_api.replace("    export class Writer","    mut u32 count;\n    export class Writer").replace(
        "this.selector = input {}","this.selector = input { count = input; }")
    native_use=record_api+'\nexport extern "C" fn native_read() -> u32 { return record_demo::out.selector; }'
    for name,api in (("impure_record_constructor",impure),("retained_native_record_reference",native_use)):
        project=root/name;create(project,record_main,api,record_wrapper)
        code,out=run(project,"build","producer")
        if code==0:
            produced=next((project/".build").rglob("producer.cbi"))
            assert b"producer::storage::record_demo::out" in archive_for(produced).read_bytes(),(name,out)
            code,out=run(project,"check","app")
        assert code!=0 and "CAT1010" in out,(name,code,out)
        print(name,"PASS",flush=True)
