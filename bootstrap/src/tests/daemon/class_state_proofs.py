"""Concrete receiver state, ownership and reference preservation through vector growth."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
example = Path(__file__).resolve().parents[4] / "examples/construction-proof/vector"
source = (example / "main.cb").read_text()
manifest = (example / "cinnabar.yaml").read_text()

def verify(name, text, failure=None, labels=()):
    with tempfile.TemporaryDirectory(prefix="class-state-" + name) as folder:
        project = Path(folder)
        (project / "main.cb").write_text(text)
        (project / "cinnabar.yaml").write_text(manifest)
        result = subprocess.run([str(compiler), "--batch", "build", str(project / "cinnabar.yaml"), "app"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
        binary = project / ".build/proof" / ("app.exe" if sys.platform == "win32" else "app")
        if failure is None:
            assert result.returncode == 0, (name,result.stdout)
            assert subprocess.run([str(binary), "a", "b"],timeout=10).returncode == 0, name
        else:
            assert result.returncode != 0 and "CAT1010" in result.stdout and failure in result.stdout, (name,result.stdout)
            for label in labels:
                assert label in result.stdout, (name,label,result.stdout)
            assert not binary.exists(),name
        print(name,"PASS",flush=True)

verify("preserved_reference",source)
grow=source.replace("reserve(2)","reserve(1)")
verify("dangling_after_growth",grow,"invalidated lifetime",("lifetime invalidated by this call",))
verify("growth_fresh_reference",grow.replace("  u08& first = bytes[0];","").replace("(i32)first","(i32)bytes[0]"))
verify("index_outside_capacity",source.replace("u08& first = bytes[0];","u08& first = bytes[3];"),
    "call to byte_vector::operator[] does not satisfy inferred requirement",("requirement originates here",))
verify("read_uninitialized_within_capacity",source.replace("u08& first = bytes[0];","u08& first = bytes[1];").replace("if (!@bytes.push_back((u08)9))","if (first == 9)"),
    "initialized")
verify("forgotten_class_release",source.replace("@this.release();",""),"constructed byte lifetimes undiscarded")
verify("second_growth_fresh_reference",grow.replace("  u08& first = bytes[0];","").replace("  return (i32)first + (i32)bytes[1] - 16;",
    "  if (!@bytes.push_back((u08)11)) { return 1; }\n  return (i32)bytes[0] + (i32)bytes[1] + (i32)bytes[2] - 27;"))

# Direct reserve is checked using exactly the same implementation.
before_push="  if (!@bytes.push_back((u08)9)) {"
verify("reference_survives_noop_reserve",source.replace(before_push,
    "  if (!@bytes.reserve(2)) { return 1; }\n"+before_push))
verify("reference_invalidated_by_reserve",source.replace(before_push,
    "  if (!@bytes.reserve(4)) { return 1; }\n"+before_push),
    "invalidated lifetime",("lifetime invalidated by this call",))
runtime=source.replace("  if (!@bytes.reserve(2)) {",
    "  if (argc < 1) { return 0; }\n  if (!@bytes.reserve((usize)argc)) {")
verify("runtime_capacity_explicit_guard",runtime.replace(before_push,
    "  if (bytes.size() >= bytes.capacity()) { return 0; }\n"+before_push))
verify("runtime_capacity_without_guard",runtime,"invalidated lifetime")

record = """class box {
  public:
    fn box() {}
    fn set(mut this, u08 value) { this.value = value; }
    u08 value;
};

fn main(i32 argc, char** argv) -> i32 {
  box first;
  box second;
  @first.set((u08)7);
  u08& reference = first.value;
  @second.set((u08)9);
  return (i32)reference - 7;
}
"""
verify("distinct_receiver_fields",record)
verify("same_receiver_field_alias",record.replace("@second.set((u08)9);","@first.set((u08)9);").replace("reference - 7","reference - 9"))
scope=record[:record.index("fn main")]+"""fn main(i32 argc, char** argv) -> i32 {
  u08* pointer;
  {
    box local;
    @local.set((u08)7);
    pointer = &local.value;
  }
  return (i32)*pointer - 7;
}
"""
verify("field_reference_after_scope",scope,"invalidated lifetime")
