"""Inductively check long, finite scalar loops and preserve safety obligations."""
import pathlib
import subprocess
import sys
import tempfile

compiler=pathlib.Path(sys.argv[1]).resolve()
manifest="""version: "2026.12"
project:
  name: ScalarLoopProof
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
source="""#["state": {"operation": "scalar", "arguments": {"value": 7}}]
extern "C" fn abs(i32 value) -> i32;
export fn remainder(i128 nanoseconds) -> i128 {
    if (nanoseconds <= 0) { return 0; }
    i128 units = 1000000;
    i128 milliseconds = nanoseconds / units;
    if (nanoseconds % units != 0) { milliseconds = milliseconds + (i128)1; }
    i128 bound = 7;
    while (milliseconds > bound) {
        discard abs((i32)bound);
        milliseconds = milliseconds - bound;
    }
    return milliseconds;
}
fn main(i32 argc, char** argv) -> i32 {
    if (remainder(2000000000) != 5) { return 1; }
    return 0;
}"""
cases={
    "closed_scalar_helper_in_loop": ("""fn add(u32 left, u32 right) -> u32 { return left + right; }
    fn main(i32 argc, char** argv) -> i32 {
        u32 total = 0;
        u32 counter = 0;
        while (counter < 1000) {
            total = add(total, counter);
            ++counter;
        }
        if (total != 499500) { return 1; }
        return 0;
    }""",None),
    "closed_scalar_helper_in_header": ("""fn less(u32 value, u32 bound) -> bool { return value < bound; }
    fn main(i32 argc, char** argv) -> i32 {
        u32 counter = 0;
        while (less(counter, 1000)) { ++counter; }
        if (counter != 1000) { return 1; }
        return 0;
    }""",None),
    "future_invalid_scalar_helper_argument": ("""fn divide(i32 divisor) -> i32 { return 100 / divisor; }
    fn main(i32 argc, char** argv) -> i32 {
        i32 counter = 0;
        while (counter < 200) {
            discard divide(100 - counter);
            ++counter;
        }
        return 0;
    }""","loop did not converge"),
    "decreasing_wide_counter": (source,None),
    "increasing_counter": ("""export fn count() -> i32 {
        i32 counter = 0;
        while (counter < 1000) { counter = counter + 1; }
        return counter;
    }
    fn main(i32 argc, char** argv) -> i32 { if (count() != 1000) { return 1; } return 0; }
    """,None),
    "nonprogress": ("""export fn loop() {
        i128 counter = 100;
        while (counter > 0) { counter = counter - (i128)0; }
    }
    fn main(i32 argc, char** argv) -> i32 { return 0; }
    ""","loop did not converge"),
    "future_signed_overflow": ("""export fn overflow() {
        i32 counter = 0;
        while (counter <= 2147483647) { counter = counter + 1; }
    }
    fn main(i32 argc, char** argv) -> i32 { return 0; }
    ""","loop did not converge"),
    "future_unsigned_wrap": ("""export fn wrap() {
        u32 counter = 0;
        while (counter <= 4294967295) { counter = counter + 1; }
    }
    fn main(i32 argc, char** argv) -> i32 { return 0; }
    ""","loop did not converge"),
    "future_invalid_access": ("""fn main(i32 argc, char** argv) -> i32 {
        u08[100] bytes;
        usize index = 0;
        while (index < 101) {
            bytes[index] = 7;
            ++index;
        }
        return 0;
    }""","loop did not converge"),
    "foreign_argument_not_proved": (source.replace('"value": 7','"value": 8'),"requires parameter"),
    # A violation beyond the concrete exploration limit must be checked on
    # the widened induction step, not skipped with the remaining iterations.
    "future_foreign_argument_not_proved": ("""#["state": {"operation": "scalar", "arguments": {"value": 1}}]
    extern "C" fn abs(i32 value) -> i32;
    fn main(i32 argc, char** argv) -> i32 {
        i32 counter = 0;
        while (counter < 200) {
            discard abs((i32)(counter < 100));
            counter = counter + 1;
        }
        return 0;
    }""","loop did not converge"),
    # Storage created outside the loop must retain its outstanding
    # lifetime debt in the summarized exit state.
    "resource_debt_survives_summary": ("""#["state": {"operation": "acquire", "family": "heap", "extent": "size", "failure": nullptr, "writable": true}]
    extern "C" fn malloc(usize size) -> mut void*;
    fn main(i32 argc, char** argv) -> i32 {
        mut u08* storage = (mut u08*)malloc(1);
        if (storage == nullptr) { return 0; }
        new u08(void) @ (storage);
        i32 counter = 0;
        while (counter < 1000) { counter = counter + 1; }
        return 0;
    }""","constructed byte lifetimes undiscarded"),
}
cases["backing_debt_survives_summary"] = (cases["resource_debt_survives_summary"][0].replace("new u08(void) @ (storage);", ""), "owned resource unreleased")
for name,(source,diagnostic) in cases.items():
    with tempfile.TemporaryDirectory(prefix="scalar-loop-"+name+"-") as tmp:
        path=pathlib.Path(tmp)
        (path/"main.cb").write_text(source)
        (path/"cinnabar.yaml").write_text(manifest)
        result=subprocess.run([str(compiler),"--batch","build",str(path/"cinnabar.yaml"),"app"],
                              text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        artifact=path/".build/proof"/("app.exe" if sys.platform=="win32" else "app")
        if diagnostic:
            assert result.returncode!=0 and "CAT1010" in result.stdout and diagnostic in result.stdout,(name,result.stdout)
            assert not artifact.exists(),name
        else:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(artifact)],timeout=10).returncode==0,name
        print(name,"PASS",flush=True)
