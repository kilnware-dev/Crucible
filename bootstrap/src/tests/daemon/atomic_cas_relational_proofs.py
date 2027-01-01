"""Compiler-defined strong CAS linearization outcomes, not a synchronization bypass."""
import pathlib
import subprocess
import sys
import tempfile

compiler=pathlib.Path(sys.argv[1]).resolve()
repository=pathlib.Path(__file__).resolve().parents[4]
platform="Windows" if sys.platform=="win32" else "Linux"
triple="x86_64-pc-windows-msvc" if sys.platform=="win32" else "x86_64-unknown-linux-gnu"
manifest=f'''version: "2026.12"
defaults:
  profile: checked
  platform: native
platforms:
  native:
    triple: {triple}
    types:
      - std::platform::{platform}
profiles:
  checked:
    optimization: O0
    proofs: true
    tests: false
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - "{(repository/"libs").as_posix()}"
'''
pre='''extern "intrinsic" fn atomic_load(i32& object, u08 ordering) -> i32;
extern "intrinsic" fn atomic_compare_exchange(mut i32& object, i32 expected, i32 desired, u08 success, u08 failure) -> i32;
fn main(i32 argc, char** argv) -> i32 {
'''
bad="i32* bad = nullptr; return *bad;"
fixed=f'''    i32 before = argc;
    i32 object = before;
    i32 observed = atomic_compare_exchange(@object, 2, 7, 4, 4);
    if (observed == 2) {{
        if (before != 2) {{ {bad} }}
        if (atomic_load(object, 4) != 7) {{ {bad} }}
    }} else {{
        if (before == 2) {{ {bad} }}
        if (atomic_load(object, 4) != observed) {{ {bad} }}
    }}
    return 0;
}}
'''
symbolic=f'''    if (argc <= 0 || argc > 128) {{ return 0; }}
    i32 before = argc;
    i32 expected = (i32)(u08)argv[0][0];
    i32 object = before;
    i32 observed = atomic_compare_exchange(@object, expected, 7, 3, 1);
    if (observed == expected) {{
        if (before != expected) {{ {bad} }}
        if (atomic_load(object, 1) != 7) {{ {bad} }}
    }} else {{
        if (before == expected) {{ {bad} }}
        if (atomic_load(object, 1) != observed) {{ {bad} }}
    }}
    return 0;
}}
'''
wide_pre=pre.replace("i32& object","u64& object").replace("i32 expected, i32 desired","u64 expected, u64 desired").replace("-> i32;","-> u64;")
wide=symbolic.replace("i32 before = argc;","u64 before = (u64)argc;").replace("i32 expected = (i32)(u08)","u64 expected = (u64)(u08)").replace("i32 object = before;","u64 object = before;").replace("i32 observed = atomic_compare_exchange","u64 observed = atomic_compare_exchange")
wrapper=f'''include <std>;
import <std::atomic>;
fn main(i32 argc, char** argv) -> i32 {{
    i32 object = argc;
    i32 expected = 2;
    bool success = std::atomic::compare_exchange(@object, @expected, 7);
    if (success) {{
        if (expected != 2 || std::atomic::load(object) != 7) {{ {bad} }}
    }} else {{
        if (expected == 2 || std::atomic::load(object) != expected) {{ {bad} }}
    }}
    return 0;
}}
'''
# Every allowed order pair, both known matched and unmatched old values.
orders="    i32 object = 0;\n"
for success,failure in ((0,0),(1,0),(1,1),(2,0),(3,0),(3,1),(4,0),(4,1),(4,4)):
    orders+=f'    if (atomic_compare_exchange(@object, 0, 1, {success}, {failure}) != 0) {{ {bad} }}\n'
    orders+=f'    if (atomic_compare_exchange(@object, 0, 2, {success}, {failure}) != 1) {{ {bad} }}\n'
    orders+=f'    if (atomic_compare_exchange(@object, 1, 0, {success}, {failure}) != 1) {{ {bad} }}\n'
orders+='    return 0;\n}\n'
negative_failure=pre+f'''    i32 object = argc;
    i32 observed = atomic_compare_exchange(@object, 2, 7, 4, 4);
    if (observed != 2) {{ if (atomic_load(object, 4) == observed) {{ {bad} }} }}
    return 0;
}}
'''
negative_success=pre+f'''    i32 object = argc;
    i32 observed = atomic_compare_exchange(@object, 2, 7, 4, 4);
    if (observed == 2) {{ if (atomic_load(object, 4) == 7) {{ {bad} }} }}
    return 0;
}}
'''
invalid_order=pre+'    i32 object = 2; discard atomic_compare_exchange(@object, 2, 7, 2, 1); return 0;\n}\n'
invalid_failure_order=invalid_order.replace('7, 2, 1','7, 4, 2')
cases=[
    ("cas_fixed_interior_expected",pre+fixed,None),
    ("cas_symbolic_expected",pre+symbolic,None),
    ("cas_wide_integer_expected",wide_pre+wide,None),
    ("std_compare_exchange_expected_update",wrapper,None),
    ("all_permitted_cas_order_pairs",pre+orders,None),
    ("failure_preserves_atomic_value",negative_failure,"live region"),
    ("success_writes_desired",negative_success,"live region"),
    ("failure_order_too_strong",invalid_order,"valid success and failure memory orders"),
    ("failure_order_cannot_release",invalid_failure_order,"valid success and failure memory orders"),
]
if sys.platform=="win32":
    # Use the repository's existing actual native spawn/join model, not a
    # new source claim that CAS acquires an arbitrary lock or protects data.
    source=(repository/"examples/thread-proof/main.cb").read_text()
    declarations=pre[:pre.index("fn main")]+'''extern "intrinsic" fn atomic_store(mut i32& object, i32 value, u08 ordering);
'''
    source=declarations+source.replace("*value = 7;","atomic_store(@*value, 7, 2);").replace("return alias - 7;","return 0;")
    witness="    i32 observed = atomic_compare_exchange(@value, 2, 9, 3, 1);\n"
    anchor="    // Uncomment either line to test compile-time race detection:"
    assert source.count(anchor)==1
    cases.append(("cas_shared_operation_no_extra_permission",source.replace(anchor,witness+anchor),None))
    witness+=f"    if (observed == 2 && atomic_load(value, 1) != 9) {{ {bad} }}\n"
    cases.append(("cas_success_not_persistent_during_interference",source.replace(anchor,witness+anchor),"live region"))

for name,source,diagnostic in cases:
    with tempfile.TemporaryDirectory(prefix="cas-relation-") as temp:
        root=pathlib.Path(temp)
        config=root/"cinnabar.yaml"
        config.write_text(manifest)
        (root/"main.cb").write_text(source)
        result=subprocess.run([str(compiler),"--batch","check",str(config),"app"],cwd=root,
            text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        if diagnostic:
            assert result.returncode!=0 and "CAT1010" in result.stdout and diagnostic in result.stdout,(name,result.stdout)
        else:
            assert result.returncode==0,(name,result.stdout)
        print(name,"PASS",flush=True)
