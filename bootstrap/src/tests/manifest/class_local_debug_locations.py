"""Actual class local debug type, ABI member layout and lifetime locations."""
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
manifest = '''version: "2026.12"
profiles:
  debug:
    optimization: O0
    debug: true
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
  ir:
    type: llvm-ir
    entry: main.cb
'''
source = '''class observed_pair {
  public:
    fn observed_pair(u08 tag, i32 value) : this.tag = tag, this.value = value {}
    fn get(this) -> i32 { return this.value; }
    u08 tag;
    i32 value;
};
using unsupported_callback = (fn(i32) -> i32)*;
class implicit_record {
    i32 number;
};
class unsupported_pair {
  public:
    fn unsupported_pair() : this.pointer = nullptr {}
    unsupported_callback pointer;
};
fn main(i32 argc, char** argv) -> i32 {
    observed_pair observed(3, 42);
    observed_pair& reference = observed;
    discard reference.get();
    observed_pair escaped(4, 17);
    observed_pair* address = &escaped;
    discard address;
    unsupported_pair unsupported;
    implicit_record generated;
    generated.number = 11;
    discard generated.number;
    implicit_record moved;
    moved.number = 17;
    discard $moved;
    observed_pair replaced(5, 1);
    observed_pair replacement(6, 2);
    replaced = $replacement;
    discard replaced.value;
    if (argc > 0) {
        return observed.get() - 42;
    }
    return (i32)observed.tag - 3;
}
'''
with tempfile.TemporaryDirectory(prefix="class-debug-") as work:
    root = pathlib.Path(work)
    config = root / "cinnabar.yaml"
    config.write_text(manifest)
    (root / "main.cb").write_text(source)
    for target in ("ir", "app"):
        result = subprocess.run([str(compiler), "--batch", "build", str(config), target],
            cwd=root, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        assert result.returncode == 0, (target, result.stdout)
    ir = (root / ".build/debug/ir.ll").read_text(encoding="utf-8")
    variable = re.search(r'!(\d+) = distinct !DILocalVariable\(name: "observed",[^\n]*type: !(\d+)', ir)
    assert variable, ir
    identity, record = variable.groups()
    assert re.search(r'!' + record + r' = (?:distinct )?!DICompositeType\(tag: DW_TAG_class_type, name: "observed_pair",[^\n]*size: 64,[^\n]*align: 32', ir), ir
    assert re.search(r'!DIDerivedType\(tag: DW_TAG_member, name: "tag",[^\n]*scope: !' + record + r',[^\n]*size: 8', ir), ir
    assert re.search(r'!DIDerivedType\(tag: DW_TAG_member, name: "value",[^\n]*scope: !' + record + r',[^\n]*size: 32,[^\n]*offset: 32', ir), ir
    assert re.search(r'#dbg_value\(ptr %[^,]+, !' + identity + r', !DIExpression\(DW_OP_deref\)', ir), ir
    assert len(re.findall(r'#dbg_value\(ptr undef, !' + identity + r',', ir)) >= 2, ir
    assert 'DILocalVariable(name: "escaped"' in ir, ir
    for visible in ("generated", "moved", "replacement"):
        local = re.search(r'!(\d+) = distinct !DILocalVariable\(name: "' + visible + r'",', ir)
        assert local, (visible, ir)
        identity = local.group(1)
        assert re.search(r'#dbg_value\(ptr %[^,]+, !' + identity + r', !DIExpression\(DW_OP_deref\)', ir), ir
        assert re.search(r'#dbg_value\(ptr undef, !' + identity + r',', ir), ir
    assert 'DILocalVariable(name: "address"' in ir, ir
    reference = re.search(r'!(\d+) = distinct !DILocalVariable\(name: "reference",[^\n]*type: !(\d+)',ir)
    assert reference,ir
    identity,ref_type=reference.groups()
    assert re.search(r'!'+ref_type+r' = !DIDerivedType\(tag: DW_TAG_reference_type',ir),ir
    assert re.search(r'store volatile ptr %[^,]+, ptr %debug\.reference',ir),ir
    assert re.search(r'#dbg_value\(ptr %debug\.reference[^,]*, !'+identity+r', !DIExpression\(DW_OP_deref\)',ir),ir
    assert re.search(r'#dbg_value\(ptr undef, !'+identity+r',',ir),ir
    for name in ("unsupported", "replaced"):
        assert f'DILocalVariable(name: "{name}"' not in ir, ir
    executable = root / ".build/debug" / ("app.exe" if sys.platform == "win32" else "app")
    assert subprocess.run([str(executable)], cwd=root, timeout=10).returncode == 0
    if sys.platform == "win32":
        pdb = executable.with_suffix(".pdb")
        assert pdb.is_file(), pdb
        pdbutil = shutil.which("llvm-pdbutil")
        if not pdbutil:
            installed = pathlib.Path(r"C:\Program Files\LLVM\bin\llvm-pdbutil.exe")
            if installed.is_file():
                pdbutil = str(installed)
        if pdbutil:
            types = subprocess.check_output([pdbutil,"dump","-types",str(pdb)], text=True, timeout=30)
            symbols = subprocess.check_output([pdbutil,"dump","-symbols",str(pdb)], text=True, timeout=30)
            record_indices = {int(index,16) for index in re.findall(r'(0x[0-9A-Fa-f]+)\s*\|\s*LF_(?:CLASS|STRUCTURE)[^\n]*observed_pair',types)}
            assert record_indices,types
            assert re.search(r'LF_MEMBER[^\n]*`tag`[^\n]*offset = 0',types),types
            assert re.search(r'LF_MEMBER[^\n]*`value`[^\n]*offset = 4',types),types
            local = re.search(r'S_LOCAL[^\n]*`observed`\n[^\n]*type=(0x[0-9A-Fa-f]+)[^\n]*\n[^\n]*S_DEFRANGE_FRAMEPOINTER_REL', symbols)
            assert local and int(local.group(1),16) in record_indices, symbols
            print("PASS native PDB class/member layout and stack defrange")
    print("PASS class local debug metadata, lifetime and conservative omissions")
