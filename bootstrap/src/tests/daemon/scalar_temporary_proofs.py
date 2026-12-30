"""Proof-only full-expression endpoints for scalar argument materialization."""
import hashlib
import pathlib
import subprocess
import sys
import tempfile

compiler=pathlib.Path(sys.argv[1]).resolve()
manifest="""version: "2026.12"
project:
  name: ScalarTemporaryProof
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
loop="""fn sink(u32 value) {}
fn main(i32 argc, char** argv) -> i32 {
    for (u32 index = 0; index < 3; ++index) {
        sink((u32)(index + 1));
    }
    return 0;
}"""
borrowed="""fn sink(u32& value, mut u32& total) {
    total = total + value;
}
fn main(i32 argc, char** argv) -> i32 {
    u32 total = 0;
    for (u32 index = 0; index < 3; ++index) {
        sink((u32)(index + 1), @total);
    }
    return (i32)total - 6;
}"""
escape="""fn remember(i32& value, mut i32*& destination) {
    destination = &value;
}
fn main(i32 argc, char** argv) -> i32 {
    i32* pointer = nullptr;
    i32 value = 7;
    remember((i32)(value + 1), @pointer);
    return *pointer - 8;
}"""
cases={
    "by_value_loop": (loop,None),
    "borrowed_scalar_loop": (borrowed,None),
    "expired_argument_alias": (escape,"invalidated lifetime"),
    # A later nontrivial temporary hoists hidden slots into entry;
    # previously emitted lifetime events must remain at their boundary.
    "expired_alias_after_hoisted_setup": ("""class Marker { u32 value; };
fn inspect(Marker& marker) {}
"""+escape.replace("    return *pointer - 8;", "    inspect(Marker());\n    return *pointer - 8;"),"invalidated lifetime"),
}
for name,(source,diagnostic) in cases.items():
    with tempfile.TemporaryDirectory(prefix="scalar-temporary-"+name+"-") as tmp:
        path=pathlib.Path(tmp)
        (path/"main.cb").write_text(source)
        (path/"cinnabar.yaml").write_text(manifest)
        command=[str(compiler),"--batch","build",str(path/"cinnabar.yaml"),"app"]
        result=subprocess.run(command,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        artifact=path/".build/proof"/("app.exe" if sys.platform=="win32" else "app")
        if diagnostic:
            assert result.returncode!=0 and "CAT1010" in result.stdout and diagnostic in result.stdout,(name,result.stdout)
            assert not artifact.exists(),name
        else:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(artifact)],timeout=10).returncode==0,name
            digest=hashlib.sha256(artifact.read_bytes()).digest()
            (path/"cinnabar.yaml").write_text(manifest.replace("proofs: true","proofs: false"))
            result=subprocess.run(command,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
            assert result.returncode==0,(name,result.stdout)
            assert hashlib.sha256(artifact.read_bytes()).digest()==digest,(name,"proof metadata changed native output")
        print(name,"PASS",flush=True)
