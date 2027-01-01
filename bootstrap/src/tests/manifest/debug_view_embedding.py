"""Source-declared, read-only debugger view embedded into the native PDB."""
import json
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

compiler=pathlib.Path(sys.argv[1]).resolve()
repo=pathlib.Path(__file__).resolve().parents[4]
local_only='--local-only' in sys.argv[2:]
provider_arg=next((x for x in sys.argv[2:] if not x.startswith('--')),None)
providers=pathlib.Path(provider_arg).resolve() if provider_arg else repo/'libs'
if not (providers/'std.cbi').is_file() and not provider_arg:
    providers=repo.parent/'libs'
manifest='''version: "2026.12"
profiles:
  debug:
    debug: true
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
custom='''#["debug_view": {"size": "count", "data": "storage", "capacity": "reserved"}]
class custom_buffer {
  public:
    fn custom_buffer(i32* storage, usize count, usize reserved)
        : this.storage = storage, this.count = count, this.reserved = reserved {}
    i32* storage;
    usize count;
    usize reserved;
};
fn main(i32 argc, char** argv) -> i32 {
    i32[3] items = {7, 8, 9};
    custom_buffer values(&items[0], 2, 3);
    discard values.count;
    return items[0] - 7;
}
'''
vector='''include <std>;
import <std::vector>;
fn main(i32 argc, char** argv) -> i32 {
    std::vector<i32> values;
    @values.push_back(7) ?? { case void: yield; default: return 1; };
    @values.reserve(16) ?? { case void: yield; default: return 2; };
    std::vector<u08> empty;
    discard empty.size();
    return values.data()[0] - 7;
}
'''

def tool(name):
    found=shutil.which(name)
    if found: return found
    path=pathlib.Path(r'C:\Program Files\LLVM\bin')/(name+'.exe')
    return str(path) if path.is_file() else None

ns={'n':'http://schemas.microsoft.com/vstudio/debugger/natvis/2010'}

def inspect(root,expected):
    if sys.platform!='win32':
        print('Executable passed; embedded PDB view is Windows-only')
        return
    pdb=root/'.build/debug/app.pdb'
    assert pdb.is_file(),pdb
    assert not list((root/'.build').rglob('*.natvis')), 'Natvis must not be a public side artifact'
    pdbutil=tool('llvm-pdbutil')
    assert pdbutil,'llvm-pdbutil is required for embedded view verification'
    named=subprocess.check_output([pdbutil,'dump','-named-streams',str(pdb)],text=True,timeout=30)
    streams=[line.strip() for line in named.splitlines() if '.natvis' in line.lower() and '/src/files/' in line.replace('\\','/').lower()]
    assert len(streams)==1,named
    stream=streams[0]
    # The named-stream table prints the stream's full source filename.
    if stream.startswith('Name: '): stream=stream[6:]
    xml=root/'verified-embedded-view.xml'
    subprocess.check_call([pdbutil,'export','--name','--stream='+stream,'--out='+str(xml),str(pdb)],timeout=30)
    document=ET.parse(xml).getroot()
    rules={rule.attrib['Name']:rule for rule in document.findall('n:Type',ns)}
    assert set(rules)==set(expected),(rules,expected)
    for name,(size,data,capacity) in expected.items():
        view=rules[name]
        guard=f'{size} <= {capacity} && ({size} == 0 || {data} != 0)'
        display=view.find('n:DisplayString',ns)
        assert display.text=='size={'+size+'}' and display.attrib.get('Condition')==guard,xml.read_text()
        expand=view.find('n:Expand',ns)
        assert expand.attrib.get('HideRawView') not in ('true','1'),xml.read_text()
        array=expand.find('n:ArrayItems',ns)
        assert array.attrib.get('Condition')==guard,xml.read_text()
        assert array.find('n:Size',ns).text==size and array.find('n:ValuePointer',ns).text==data,xml.read_text()
        items={item.attrib['Name']:item.text for item in expand.findall('n:Item',ns)}
        assert items=={'[size]':size,'[capacity]':capacity},xml.read_text()
        assert not view.findall('.//n:Intrinsic',ns) and not view.findall('.//n:Exec',ns),xml.read_text()
    print('PASS PDB embedded declarative views for '+', '.join(expected),flush=True)

def run(source,expected,provider=None):
    with tempfile.TemporaryDirectory(prefix='cinnabar-debug-view-') as name:
        root=pathlib.Path(name)
        config=root/'cinnabar.yaml'
        text=manifest
        if provider is not None:
            text=text.replace('targets:', 'providers:\n  - type: directory\n    path: '+json.dumps(provider.as_posix())+'\ntargets:')
        config.write_text(text)
        (root/'main.cb').write_text(source)
        built=subprocess.run([str(compiler),'--batch','build',str(config),'app'],cwd=root,text=True,
            stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=90)
        assert built.returncode==0,built.stdout
        executable=root/'.build/debug'/('app.exe' if sys.platform=='win32' else 'app')
        assert subprocess.run([str(executable)],cwd=root,timeout=10).returncode==0
        inspect(root,expected)

run(custom,{'custom_buffer':('count','storage','reserved')})
for label,source in (
    ('arbitrary_expression',custom.replace('"storage", "capacity"','"storage()", "capacity"',1)),
    ('missing_field',custom.replace('"size": "count"','"size": "absent"',1)),
    ('signed_count',custom.replace('usize count','i32 count')),
    ('unknown_key',custom.replace('"capacity": "reserved"','"other": "reserved"',1)),
    ('wrong_entity',custom.replace('#["debug_view": {"size": "count", "data": "storage", "capacity": "reserved"}]\n','',1).replace('fn main(', '#["debug_view": {"size": "count", "data": "storage", "capacity": "reserved"}]\nfn main('))):
    with tempfile.TemporaryDirectory(prefix='invalid-debug-view-') as name:
        root=pathlib.Path(name)
        config=root/'cinnabar.yaml'; config.write_text(manifest)
        (root/'main.cb').write_text(source)
        result=subprocess.run([str(compiler),'--batch','check',str(config),'app'],cwd=root,text=True,
            stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=30)
        assert result.returncode!=0 and 'CAT1006' in result.stdout and 'debug_view' in result.stdout,(label,result.stdout)
        print(label,'PASS',flush=True)
if not local_only:
    assert (providers/'std.cbi').is_file(),providers
    run(vector,{'std::vector<i32>':('length','data','capacity'),'std::vector<u08>':('length','data','capacity')},providers)
