"""Source-only deferred lifetime export: actual consumer owns the proof.

Build only a tiny static producer so a real CBI/archive can be consumed;
consumers are semantic check-only. No application is executed. A deferred
source body has no callable native binding and the concrete caller must
re-lower and verify its retained source.
"""
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

exe = pathlib.Path(sys.argv[1]).resolve(strict=True)
base_manifest = """version: "2026.12"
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
"""
api = """namespace deferred_demo {
    export template<typename value_t>
    class Box {
      public:
        value_t value;
        fn ~Box() { this.value = value_t(); }
    }
    export fn end_if(mut Box<i32>* item, bool last) {
        if (last) { discard $*item; }
    }
    export template<typename value_t>
    fn generic_end(mut value_t* item, bool last) {
        if (last) { discard $*item; }
    }
    export fn instantiate_without_call() {
        if (false) {
            mut Box<i32>* absent = nullptr;
            generic_end<Box<i32>>(absent, true);
        }
    }
    export class Plain {
      public:
        i32 value;
    }
    export fn proved_end(mut Plain* item, bool last) {
        if (last) { discard $*item; }
    }
    export fn verified_identity(i32 value) -> i32 { return value; }
}
"""
allocator = """abstract #memory memory;
extern "C" abstract fn malloc(usize size) -> mut void* {
    mut void* ptr = malloc(size);
    if (ptr == nullptr) { return ptr; }
    memory += { ptr, size, 4 };
    return ptr;
}
extern "C" abstract fn free(mut void* ptr) {
    free(ptr);
    if (ptr == nullptr) { return; }
    memory -= ptr;
}
"""
acquire = """mut deferred_demo::Box<i32>* storage = (mut deferred_demo::Box<i32>*)malloc(#sizeof(deferred_demo::Box<i32>));
if (storage == nullptr) { return 0; }
new deferred_demo::Box<i32>() @ (storage);
storage->value = 7;
"""
def run(root, action, target):
    env = os.environ.copy()
    env["NO_COLOR"] = "1"
    result = subprocess.run([str(exe), "--batch", action, str(root / "cinnabar.yaml"), target],
        cwd=root, env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=90)
    return result.returncode, (result.stdout + result.stderr).decode("utf-8", errors="replace")

def producer(root, source):
    root.mkdir()
    (root / "cinnabar.yaml").write_text(base_manifest +
        '  producer:\n    type: static\n    entry: producer.cb\n', encoding="utf-8")
    (root / "producer.cb").write_text(
        'module producer { include "api.cb"; import "api.cb"; }', encoding="utf-8")
    (root / "api.cb").write_text(source, encoding="utf-8")

def consumer(root, library, body, proofs=True):
    root.mkdir()
    manifest = base_manifest if proofs else base_manifest.replace("proofs: true", "proofs: false")
    (root / "cinnabar.yaml").write_text(manifest +
        '  app:\n    type: executable\n    entry: main.cb\n    library-paths:\n      - '
        + json.dumps(library.as_posix()) + '\n', encoding="utf-8")
    (root / "main.cb").write_text("include <producer>; import <producer>;\n" + allocator +
        "fn main(i32 argc, char** argv) -> i32 {\n" + body + "\n}", encoding="utf-8")

with tempfile.TemporaryDirectory(prefix="deferred-source-lifetime-") as directory:
    root = pathlib.Path(directory)
    source = root / "producer"
    producer(source, api)
    code, output = run(source, "build", "producer")
    assert code == 0, (code, output)
    descriptors = list((source / ".build").rglob("producer.cbi"))
    assert len(descriptors) == 1, descriptors
    descriptor = descriptors[0]
    library = descriptor.parent
    data = descriptor.read_text(encoding="utf-8")
    assert "STATE-SOURCE-REPLAY-1 1" in data, data
    # The source contains the name; an ordinal/symbol entry must not bind it.
    assert not re.search(r'^\d+ "[^\r\n]*end_if', data, re.MULTILINE), data
    assert not re.search(r'^\d+ "[^\r\n]*proved_end', data, re.MULTILINE), (
        "descriptive lifetime proof has no executable CBI contract and must retain source", data)
    assert re.search(r'^\d+ "[^\r\n]*verified_identity', data, re.MULTILINE), (
        "public helper with an executable scalar contract lost its native binding", data)
    print("producer_source_only_and_verified_binding PASS", flush=True)

    cases = [
        ("verified_native_contract_caller_accepts", "return deferred_demo::verified_identity(7);", 0, None),
        ("symbolically_proved_source_replay_accepts", "mut deferred_demo::Plain* storage = (mut deferred_demo::Plain*)malloc(#sizeof(deferred_demo::Plain)); if (storage == nullptr) { return 0; } new deferred_demo::Plain() @ (storage); storage->value = 7; deferred_demo::proved_end(storage, true); free(storage); return 0;", 0, None),
        ("concrete_caller_accepts", acquire +
         "deferred_demo::end_if(storage, true); free(storage); return 0;", 0, None),
        ("generic_concrete_caller_accepts", acquire +
         "deferred_demo::generic_end<deferred_demo::Box<i32>>(storage, true); free(storage); return 0;", 0, None),
        ("generic_concrete_stack_rejected",
         "mut deferred_demo::Box<i32> object; deferred_demo::generic_end<deferred_demo::Box<i32>>(&object, true); return 0;", 1, "CAT1010"),
        ("concrete_stack_rejected",
         "mut deferred_demo::Box<i32> object; deferred_demo::end_if(&object, true); return 0;", 1, "CAT1010"),
        ("concrete_null_rejected", "deferred_demo::end_if(nullptr, true); return 0;", 1, "CAT1010"),
        ("unused_consumer_source", "return 0;", 0, None),
    ]
    for name, body, expected, message in cases:
        project = root / name
        consumer(project, library, body)
        code, output = run(project, "check", "app")
        assert code == expected and (not message or message in output), (name, code, output)
        print(name, "PASS", flush=True)

    # Instantiation/type checking is not a call. Even a concrete
    # ordinary source body with an unprovable operation is harmless if
    # omitted, or reached only on an impossible branch of an entry root.
    ordinary_bad = "fn never_called() { mut i32* p = nullptr; *p = 1; }\n"
    generic_bad = "template<typename value_t> fn generic_bad(mut value_t* p) { *p = value_t(); }\n"
    root_cases = [
        ("ordinary_unused_not_proof_root", ordinary_bad, "return 0;", 0),
        ("ordinary_impossible_call_not_proof_root", ordinary_bad, "if (false) { never_called(); } return 0;", 0),
        ("ordinary_actual_bad_call_rejected", ordinary_bad, "never_called(); return 0;", 1),
        ("instantiated_generic_no_actual_call", generic_bad, "if (false) { generic_bad<i32>(nullptr); } return 0;", 0),
        ("instantiated_generic_actual_bad_call_rejected", generic_bad, "generic_bad<i32>(nullptr); return 0;", 1),
        ("native_entry_remains_independent", 'export extern "C" '+ordinary_bad, "return 0;", 1),
        ("native_pointer_input_cannot_assume_precondition", 'extern "C" fn native_input(mut i32* p) { *p = 1; }\n', "return 0;", 1),
        ("address_entry_cannot_assume_precondition", 'fn needs_input(mut i32* p) { *p = 1; }\nusing Callback = (fn(mut i32*) -> void)*;\n', "Callback callback = &needs_input; return 0;", 1),
    ]
    for name, declarations, body, expected in root_cases:
        project = root / name
        consumer(project, library, body)
        program = project / "main.cb"
        program.write_text(program.read_text(encoding="utf-8").replace("fn main(", declarations + "fn main("), encoding="utf-8")
        code, output = run(project, "check", "app")
        assert code == expected and (not expected or "CAT1010" in output), (name, code, output)
        print(name, "PASS", flush=True)

    project = root / "legacy"
    consumer(project, library, "return 0;", proofs=False)
    code, output = run(project, "check", "app")
    assert code != 0 and "source replay requires enabled state verification" in output, output
    print("unchecked_consumer_rejected PASS", flush=True)

    # A scalar function in a dependent/global archive cannot publish the
    # standalone scalar CBI format. It must remain actual replayable source,
    # rather than retaining a misleading native binding with no contract.
    dependent = root / "dependent-scalar"
    producer(dependent, api + "\nmut i32 archive_global = 1;\n")
    code, output = run(dependent, "build", "producer")
    assert code == 0, output
    dep_cbi = list((dependent / ".build").rglob("producer.cbi"))
    assert len(dep_cbi) == 1, dep_cbi
    dep_data = dep_cbi[0].read_text(encoding="utf-8")
    assert not re.search(r'^\d+ "[^\r\n]*verified_identity', dep_data, re.MULTILINE), dep_data
    caller = root / "dependent_scalar_source_caller"
    consumer(caller, dep_cbi[0].parent, "return deferred_demo::verified_identity(7);")
    code, output = run(caller, "check", "app")
    assert code == 0, output
    print("nonstandalone_scalar_source_replay_accepts PASS", flush=True)

    # A deferred ordinary helper may be retained *internally* when an
    # actual native ABI entry proves its concrete call. It must not be
    # omitted from that entry's body or exposed as an unchecked CBI symbol.
    retained = root / "retained-native-helper"
    producer(retained, api + allocator + '\nexport extern "C" fn native_entry() -> i32 {\n' + acquire +
        "deferred_demo::end_if(storage, true); free(storage); return 0;\n}")
    code, output = run(retained, "build", "producer")
    assert code == 0, output
    retained_cbi = list((retained / ".build").rglob("producer.cbi"))
    assert len(retained_cbi) == 1, retained_cbi
    retained_data = retained_cbi[0].read_text(encoding="utf-8")
    assert not re.search(r'^\d+ "[^\r\n]*end_if', retained_data, re.MULTILINE), retained_data
    assert re.search(r'^\d+ "[^\r\n]*native_entry', retained_data, re.MULTILINE), retained_data
    print("actual_native_entry_retains_private_verified_call PASS", flush=True)

    # An uncalled source-only defect is never a verified native body.
    # Its actual caller must diagnose it; a native ABI entry invoking it
    # must also reject the producer itself.
    bad = root / "bad-producer"
    bad_source = api.replace("if (last) { discard $*item; }",
        "mut i32* bad = nullptr; *bad = 1; if (last) { discard $*item; }")
    producer(bad, bad_source)
    code, output = run(bad, "build", "producer")
    assert code == 0, output
    bad_descriptors = list((bad / ".build").rglob("producer.cbi"))
    assert len(bad_descriptors) == 1, bad_descriptors
    bad_data = bad_descriptors[0].read_text(encoding="utf-8")
    assert not re.search(r'^\d+ "[^\r\n]*end_if', bad_data, re.MULTILINE), bad_data
    actual = root / "actual_bad_producer_call"
    consumer(actual, bad_descriptors[0].parent, acquire +
        "deferred_demo::end_if(storage, true); free(storage); return 0;")
    code, output = run(actual, "check", "app")
    assert code == 1 and "CAT1010" in output, output
    print("source_only_local_defect_actual_call_rejected PASS", flush=True)
    native = root / "native-bad-producer"
    producer(native, bad_source + '\nexport extern "C" fn native_entry() { deferred_demo::end_if(nullptr, true); }')
    code, output = run(native, "check", "producer")
    assert code == 1 and "CAT1010" in output, output
    print("native_actual_call_defect_rejected PASS", flush=True)

    # Changed source must be checked as source, not blessed by the old
    # matching native archive for this unbound function.
    tampered = root / "tampered-library"
    shutil.copytree(library, tampered)
    modified = tampered / descriptor.name
    original = "if (last) { discard $*item; }"
    defect = "mut i32* p=nullptr; *p=1;".ljust(len(original))
    assert len(defect) == len(original)
    raw_descriptor = descriptor.read_bytes()
    changed = raw_descriptor.replace(original.encode("utf-8"), defect.encode("utf-8"))
    assert changed != raw_descriptor
    modified.write_bytes(changed)
    project = root / "tampered-consumer"
    consumer(project, tampered, acquire +
        "deferred_demo::end_if(storage, true); free(storage); return 0;")
    code, output = run(project, "check", "app")
    assert code != 0 and "CAT1010" in output, output
    print("changed_source_not_trusted PASS", flush=True)
