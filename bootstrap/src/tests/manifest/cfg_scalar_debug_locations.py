"""Root-scope scalar debug locations across actual CFG boundaries."""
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
source = '''fn main(i32 argc, char** argv) -> i32 {
    if (argc < 0 || argc > 64) { return 0; }
    i32 observed = argc;
    i32 doubled = observed * 2;
    i32 escaped = observed;
    i32* address = &escaped;
    discard *address;
    if (doubled > 0) {
        i32 nested = doubled;
        discard nested;
        return 0;
    }
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="cfg-debug-") as work:
    root = pathlib.Path(work)
    config = root / "cinnabar.yaml"
    config.write_text(manifest)
    (root / "main.cb").write_text(source)
    for target in ("ir", "app"):
        result = subprocess.run([str(compiler), "--batch", "build", str(config), target],
            cwd=root, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        assert result.returncode == 0, (target, result.stdout)
    ir = (root / ".build/debug/ir.ll").read_text(encoding="utf-8")
    for name in ("observed", "doubled"):
        variable = re.search(r'!(\d+) = distinct !DILocalVariable\(name: "' + name + r'",[^\n]*', ir)
        assert variable, (name, ir)
        identity = variable.group(1)
        assert re.search(r'#dbg_value\(ptr %[^,]+, !' + identity + r', !DIExpression\(DW_OP_deref\)', ir), ir
        assert len(re.findall(r'#dbg_value\(ptr undef, !' + identity + r',', ir)) >= 2, ir
    for name in ("address", "argv"):
        assert f'DILocalVariable(name: "{name}"' in ir, ir
    for name in ("escaped", "nested"):
        assert f'DILocalVariable(name: "{name}"' not in ir, ir
    if sys.platform == "win32":
        pdb = root / ".build/debug/app.pdb"
        assert pdb.is_file(), pdb
        pdbutil = shutil.which("llvm-pdbutil")
        if not pdbutil:
            installed = pathlib.Path(r"C:\Program Files\LLVM\bin\llvm-pdbutil.exe")
            if installed.is_file():
                pdbutil = str(installed)
        if pdbutil:
            symbols = subprocess.check_output([pdbutil,"dump","-symbols",str(pdb)], text=True, timeout=30)
            for name in ("observed", "doubled"):
                assert re.search(r'S_LOCAL[^\n]*`' + name + r'`\n[^\n]*type=0x0074[^\n]*\n[^\n]*S_DEFRANGE_FRAMEPOINTER_REL', symbols), symbols
            print("PASS native PDB S_LOCAL/int and frame-pointer defranges")
    print("PASS root-scope CFG scalar debug metadata and conservative omissions")
