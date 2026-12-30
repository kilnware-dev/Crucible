"""Checked mathematical range transfer for nonconstant wide integers."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
manifest = """version: "2026.12"
project:
  name: WideRangeProof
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
# Exported functions are checked across their entire input domain, not only
# the concrete arguments supplied by the native executable.
cases = {
    "clock_scaled_ticks": ("""export fn scale(i64 ticks, i64 frequency) -> i128 {
        if (frequency <= 0) { return 0; }
        return ((i128)ticks * (i128)1000000000) / (i128)frequency;
    }
    fn main(i32 argc, char** argv) -> i32 {
        if (scale(-7, 2) != (i128)-3500000000) { return 1; }
        return 0;
    }""", None),
    "utc_unsigned_ticks": ("""export fn utc(u64 ticks) -> i128 {
        i128 epoch = 116444736000000000;
        return ((i128)ticks - epoch) * (i128)100;
    }
    fn main(i32 argc, char** argv) -> i32 {
        if (utc(116444736000000001) != 100) { return 1; }
        return 0;
    }""", None),
    "duration_division_ceil": ("""export fn milliseconds(i128 nanoseconds) -> i128 {
        if (nanoseconds <= 0) { return 0; }
        i128 units = 1000000;
        i128 result = nanoseconds / units;
        if (nanoseconds % units != 0) { result = result + (i128)1; }
        return result;
    }
    fn main(i32 argc, char** argv) -> i32 {
        if (milliseconds(1000001) != 2 || milliseconds(-1) != 0) { return 1; }
        return 0;
    }""", None),
    "wide_positive_guard": ("""export fn increment(i128 value) -> i128 {
        i128 maximum = 170141183460469231731687303715884105727;
        if (value == maximum) { return 0; }
        return value + (i128)1;
    }
    fn main(i32 argc, char** argv) -> i32 {
        return (i32)(increment(6) - (i128)7);
    }""", None),
    "guarded_negative_quotient": ("""export fn negate(i128 value) -> i128 {
        i128 minimum = -170141183460469231731687303715884105728;
        if (value == minimum) { return 0; }
        return value / (i128)-1;
    }
    fn main(i32 argc, char** argv) -> i32 { return (i32)negate(0); }""", None),
    "unguarded_add_overflow": ("""export fn increment(i128 value) -> i128 { return value+(i128)1; }
    fn main(i32 argc, char** argv) -> i32 { return 0; }""", "signed arithmetic requires proof"),
    "unguarded_multiply_overflow": ("""export fn twice(i128 value) -> i128 { return value*(i128)2; }
    fn main(i32 argc, char** argv) -> i32 { return 0; }""", "signed arithmetic requires proof"),
    "unguarded_quotient_overflow": ("""export fn negate(i128 value) -> i128 { return value/(i128)-1; }
    fn main(i32 argc, char** argv) -> i32 { return 0; }""", "signed division requires a representable quotient"),
    "unguarded_zero": ("""export fn divide(i128 value, i128 divisor) -> i128 { return value/divisor; }
    fn main(i32 argc, char** argv) -> i32 { return 0; }""", "division requires a proven nonzero divisor"),
    "below_i64_min_is_reachable": ("""export fn decrease(i128 value) -> i128 {
        if (value < (i128)-9223372036854775808) { return value - (i128)1; }
        return 0;
    }
    fn main(i32 argc, char** argv) -> i32 { return 0; }""", "signed arithmetic requires proof"),
    "unsigned_cast_can_be_negative": ("""export fn reinterpret(u128 value) -> i128 {
        return (i128)value + (i128)1;
    }
    fn main(i32 argc, char** argv) -> i32 { return 0; }""", "signed arithmetic requires proof"),
}
for name,(source,diagnostic) in cases.items():
    with tempfile.TemporaryDirectory(prefix="wide-range-"+name+"-") as temp:
        path=pathlib.Path(temp)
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
