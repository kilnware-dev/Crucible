"""Real source-positioned destructor calls, including a member in another file."""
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
classes = '''class leaf {
  public:
    fn leaf() {}
    fn ~leaf() {
        this.number = 0;
    }
    i32 number;
}
class wrapper { leaf item; }
'''
body = '''fn main(i32 argc, char** argv) -> i32 {
    leaf direct;
    discard $direct;
    wrapper composed;
    discard $composed;
    return 0;
}
'''

def tool(name):
    found = shutil.which(name)
    if found:
        return found
    path = pathlib.Path(r"C:\Program Files\LLVM\bin") / (name + ".exe")
    return str(path) if path.is_file() else None

def inspect_native(root, caller_lines, destructor_source):
    if sys.platform != "win32":
        return
    pdb = root / ".build/debug/app.pdb"
    image = root / ".build/debug/app.exe"
    assert pdb.is_file(), pdb
    pdbutil, objdump = tool("llvm-pdbutil"), tool("llvm-objdump")
    if not pdbutil or not objdump:
        return
    symbols = subprocess.check_output([pdbutil,"dump","--symbols","--modi=0",str(pdb)], text=True, timeout=30)
    main = re.search(r'S_GPROC32[^\n]*`main`\n[^\n]*addr = 0001:(\d+), code size = (\d+)', symbols)
    destructor = re.search(r'S_LPROC32[^\n]*`leaf::~leaf`\n[^\n]*addr = 0001:(\d+), code size = (\d+)', symbols)
    assert main and destructor, symbols
    main_start, main_size = map(int,main.groups())
    destructor_start, destructor_size = map(int,destructor.groups())
    assembly = subprocess.check_output([objdump,"-d","--no-show-raw-insn",str(image)], text=True, timeout=30)
    base_match = re.search(r'^([0-9a-fA-F]+) <\.text>:',assembly,re.MULTILINE)
    assert base_match, assembly[:300]
    base=int(base_match.group(1),16)
    calls=[]
    for address,target in re.findall(r'^([0-9a-fA-F]+):[^\n]*\bcallq?\s+0x([0-9a-fA-F]+)',assembly,re.MULTILINE):
        address,target=int(address,16)-base,int(target,16)-base
        if main_start<=address<main_start+main_size and target==destructor_start:
            calls.append(address)
    assert len(calls)==2, calls
    lines = subprocess.check_output([pdbutil,"dump","-l","--modi=0",str(pdb)], text=True, timeout=30)
    ranges=[]
    current_file=None
    current=None
    for row in lines.splitlines():
        source = re.match(r'^(.+\.cb) \(MD5:',row)
        if source:
            current_file=pathlib.Path(source.group(1)).name
            continue
        extent = re.match(r'\s*0001:([0-9a-fA-F]+)-([0-9a-fA-F]+), line/addr entries',row)
        if extent:
            current=(current_file,int(extent.group(1),16),int(extent.group(2),16),[])
            ranges.append(current)
            continue
        if current:
            current[3].extend((int(address,16),int(line)) for line,address in re.findall(r'(\d+)\s+([0-9a-fA-F]{8})\s+!',row))
    def source_at(address):
        for file,start,end,rows in ranges:
            if start<=address<end:
                before=[(offset,line) for offset,line in rows if offset<=address]
                if before:
                    return file,max(before)[1]
        return None
    assert [source_at(call) for call in calls]==[("main.cb",line) for line in caller_lines], (calls,lines)
    assert source_at(destructor_start)==(destructor_source,5), (destructor_start,lines)
    assert source_at(destructor_start+destructor_size-1)==(destructor_source,4), lines
    print("PASS native caller expression lines and destructor-body PDB sequence points",flush=True)

for separate in (False,True):
    with tempfile.TemporaryDirectory(prefix="destructor-step-") as work:
        root=pathlib.Path(work)
        config=root/"cinnabar.yaml"
        config.write_text(manifest)
        if separate:
            (root/"helper.cb").write_text(classes.replace("class leaf", "export class leaf").replace("class wrapper", "export class wrapper"))
            (root/"main.cb").write_text('include "helper.cb";\nimport "helper.cb";\n'+body)
            caller_lines=(5,7)
        else:
            (root/"main.cb").write_text(classes+body)
            caller_lines=(12,14)
            result=subprocess.run([str(compiler),"--batch","build",str(config),"ir"],cwd=root,text=True,
                stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
            assert result.returncode==0,result.stdout
            ir=(root/".build/debug/ir.ll").read_text(encoding="utf-8")
            main=re.search(r'define i32 @main[^\n]*!dbg !(\d+) \{',ir)
            function=re.search(r'define void @"leaf::~leaf[^\n]*!dbg !(\d+) \{',ir)
            assert main and function,ir
            calls=re.findall(r'call void @"leaf::~leaf[^\n]*!dbg !(\d+)',ir)
            assert len(calls)==2,ir
            for call,line in zip(calls,caller_lines):
                assert re.search(r'!'+call+r' = !DILocation\(line: '+str(line)+r', scope: !'+main.group(1)+r'\)',ir),ir
            assert re.search(r'!'+function.group(1)+r' = distinct !DISubprogram\(name: "leaf::~leaf"[^\n]*line: 4,',ir),ir
            assert re.search(r'!DILocation\(line: 5, scope: !'+function.group(1)+r'\)',ir),ir
        result=subprocess.run([str(compiler),"--batch","build",str(config),"app"],cwd=root,text=True,
            stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        assert result.returncode==0,result.stdout
        inspect_native(root,caller_lines,"helper.cb" if separate else "main.cb")
        print("PASS " + ("cross-file" if separate else "same-file") + " direct/nested destructor debug mapping",flush=True)
