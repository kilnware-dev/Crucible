"""Private source ABI callback omission and actual escape witnesses.

A small static archive is built for a real CBI descriptor. All consumer
checks are semantic-only; no application or native callback is executed.
"""
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile

exe=pathlib.Path(sys.argv[1]).resolve(strict=True)
manifest="""version: "2026.12"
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
api="""namespace callback_demo {
    export using Callback = (extern "system" fn(mut i32*) -> i32)*;
    extern "system" fn hidden_callback(mut i32* value) -> i32 { return *value; }
    export fn acquire_callback() -> Callback { return &hidden_callback; }
    export using SafeCallback = (extern "system" fn(i32) -> i32)*;
    extern "system" fn hidden_safe(i32 value) -> i32 { return value; }
    export fn acquire_safe() -> SafeCallback { return &hidden_safe; }
}
"""
def run(root, action, target):
    env=os.environ.copy();env["NO_COLOR"]="1"
    result=subprocess.run([str(exe),"--batch",action,str(root/"cinnabar.yaml"),target],cwd=root,
        env=env,stdin=subprocess.DEVNULL,capture_output=True,timeout=60)
    return result.returncode,(result.stdout+result.stderr).decode("utf-8",errors="replace")

def producer(root,source):
    root.mkdir()
    (root/"cinnabar.yaml").write_text(manifest+'  producer:\n    type: static\n    entry: producer.cb\n',encoding="utf-8")
    (root/"producer.cb").write_text('module producer { include "api.cb"; import "api.cb"; }',encoding="utf-8")
    (root/"api.cb").write_text(source,encoding="utf-8")

def consumer(root,library,body):
    root.mkdir()
    (root/"cinnabar.yaml").write_text(manifest+'  app:\n    type: executable\n    entry: main.cb\n    library-paths:\n      - '+json.dumps(library.as_posix())+'\n',encoding="utf-8")
    (root/"main.cb").write_text('include <producer>; import <producer>;\nfn main(i32 argc, char** argv) -> i32 {\n'+body+'\n}',encoding="utf-8")

with tempfile.TemporaryDirectory(prefix="private-abi-callback-") as temp:
    root=pathlib.Path(temp); source=root/"producer"
    producer(source,api)
    code,out=run(source,"build","producer"); assert code==0,(code,out)
    descriptors=list((source/".build").rglob("producer.cbi")); assert len(descriptors)==1,descriptors
    data=descriptors[0].read_text(encoding="utf-8")
    assert "STATE-SOURCE-REPLAY-1 1" in data,data
    assert not re.search(r'^\d+ "[^\r\n]*(hidden_callback|hidden_safe|acquire_callback)',data,re.M),data
    print("omitted_private_abi_callback_source_only PASS",flush=True)
    library=descriptors[0].parent
    for name,body,expected in [
        ("unused_callback_consumer", "return 0;",0),
        ("actual_safe_callback_escapes", "callback_demo::SafeCallback callback = callback_demo::acquire_safe(); return 0;",0),
        ("actual_unsafe_callback_escapes", "callback_demo::Callback callback = callback_demo::acquire_callback(); return 0;",1),
        ("actual_unsafe_callback_call", "callback_demo::Callback callback = callback_demo::acquire_callback(); return callback(nullptr);",1),
    ]:
        project=root/name;consumer(project,library,body)
        code,out=run(project,"check","app")
        assert code==expected and (not expected or "CAT1010" in out),(name,code,out)
        print(name,"PASS",flush=True)
    variants=[
        ("actual_native_escape_rejects",api+'\nexport extern "C" fn expose_callback() -> callback_demo::Callback { return callback_demo::acquire_callback(); }'),
        ("actual_global_initializer_escape_rejects",api.replace('export fn acquire_callback()','Callback globally_retained = &hidden_callback;\n    export fn acquire_callback()')),
        ("public_native_entry_remains_mandatory",api+'\nexport extern "system" fn external_callback(mut i32* value) -> i32 { return *value; }'),
    ]
    for name,text in variants:
        project=root/name;producer(project,text)
        code,out=run(project,"check","producer")
        assert code==1 and "CAT1010" in out,(name,code,out)
        print(name,"PASS",flush=True)
