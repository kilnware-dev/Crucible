"""Actual imported vector specializations and nested record PDB layouts."""
import json
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repo = pathlib.Path(__file__).resolve().parents[4]
providers = repo / 'libs'
if not (providers / 'std.cbi').is_file():
    providers = repo.parent / 'libs'
assert (providers / 'std.cbi').is_file(), providers
manifest = '''version: "2026.12"
profiles:
  debug:
    optimization: O0
    debug: true
    proofs: true
providers:
  - type: directory
    path: ''' + json.dumps(providers.as_posix()) + '\n' + '''targets:
  app:
    type: executable
    entry: main.cb
'''
source = '''include <std>;
import <std::vector>;
import <std::optional>;
import <std::string>;
class implicit_wrapper {
    std::string value;
    fn lookup(auto this) -> auto(this) std::string& | std::no_value { return @this.value; }
};
template<typename element_t>
class slot_pool {
  public:
    fn slot_pool() {}
    fn empty(this) -> bool { return this.slots.empty(); }
  private:
    std::vector<std::optional<element_t>> slots;
    std::vector<usize> free_slots;
};
class registration {
  public:
    fn registration() : this.storage = nullptr {}
    template<typename element_t>
    fn register_pool(mut this, mut slot_pool<element_t>& pool) {
        this.storage = (mut void*)&pool;
    }
    mut void* storage;
};
class inner_record {
  public:
    fn inner_record() : this.number = 5 {}
    i32 number;
};
class outer_record {
  public:
    fn outer_record() {}
    u08 tag;
    inner_record inner;
    std::vector<i32> data;
};
fn borrow(outer_record& value) -> i32 { return value.inner.number; }
using unsupported_callback = (fn(i32) -> i32)*;
class unsupported_record {
  public:
    fn unsupported_record() : this.callback = nullptr {}
    unsupported_callback callback;
};
class pointer_record {
  public:
    fn pointer_record() : this.data = nullptr, this.count = 0 {}
    unsupported_record* data;
    usize count;
};
fn main(i32 argc, char** argv) -> i32 {
    std::vector<i32> values;
    @values.push_back(7) ?? { case void: yield; default: return 1; };
    @values.reserve(16) ?? { case void: yield; default: return 2; };
    std::vector<u08> bytes;
    std::string direct_string;
    @direct_string.append("hello", 5) ?? { case void: yield; default: return 3; };
    implicit_wrapper implicit_string;
    @implicit_string.value.append("world", 5) ?? { case void: yield; default: return 4; };
    std::string* raw_string = &direct_string;
    discard raw_string;
    std::string& direct_ref = direct_string;
    std::string& dispatched_ref = implicit_string.lookup() ?? {
        case std::string& value: yield value;
        case std::no_value: return 5;
    };
    if (direct_ref.size() != dispatched_ref.size()) { return 6; }
    slot_pool<i32> pool;
    registration owner;
    @owner.register_pool<i32>(@pool);
    if (!pool.empty()) { return 3; }
    outer_record nested;
    pointer_record forward;
    unsupported_record unsupported;
    if (argc > 0) { return values.data()[0] + borrow(nested) - 12; }
    return nested.inner.number - 5;
}
'''

def llvm_tool(name):
    found = shutil.which(name)
    if found:
        return found
    path = pathlib.Path(r"C:\Program Files\LLVM\bin") / (name + '.exe')
    return str(path) if path.is_file() else None

with tempfile.TemporaryDirectory(prefix='recursive-debug-types-') as work:
    root = pathlib.Path(work)
    config = root / 'cinnabar.yaml'
    config.write_text(manifest)
    (root / 'main.cb').write_text(source)
    # The executable target checks actual reachable imported source operations.
    # The source-only llvm-ir target independently checks unrelated std entry
    # contracts and is not an equivalent proof root for this program.
    result = subprocess.run([str(compiler),'--batch','build',str(config),'app'],cwd=root,
        text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
    assert result.returncode == 0, result.stdout
    exe=root/'.build/debug'/('app.exe' if sys.platform=='win32' else 'app')
    assert subprocess.run([str(exe)],cwd=root,timeout=10).returncode==0
    if sys.platform=='win32':
        pdb=exe.with_suffix('.pdb')
        assert pdb.is_file(),pdb
        pdbutil=llvm_tool('llvm-pdbutil')
        assert pdbutil, 'llvm-pdbutil is required to verify native CodeView records'
        types=subprocess.check_output([pdbutil,'dump','-types',str(pdb)],text=True,timeout=30)
        symbols=subprocess.check_output([pdbutil,'dump','-symbols',str(pdb)],text=True,timeout=30)
        headers=list(re.finditer(r'^\s*(0x[0-9A-Fa-f]+)\s*\|\s*LF_[^\n]+',types,re.MULTILINE))
        records={int(match.group(1),16):types[match.start():headers[index+1].start() if index+1<len(headers) else len(types)]
            for index,match in enumerate(headers)}
        def record(index,name,size):
            body=records[index]
            assert re.search(r'LF_(?:CLASS|STRUCTURE)[^\n]*`'+re.escape(name)+r'`',body),body
            assert re.search(r'\bsizeof '+str(size)+r'\b',body) and 'forward ref' not in body,body
            fields=int(re.search(r'field list: (0x[0-9A-Fa-f]+)',body).group(1),16)
            return fields
        def local(variable,name,size):
            symbol=re.search(r'S_LOCAL[^\n]*`'+variable+r'`\n[^\n]*type=(0x[0-9A-Fa-f]+)[^\n]*\n[^\n]*S_DEFRANGE_FRAMEPOINTER_REL',symbols)
            assert symbol,(variable,symbols)
            index=int(symbol.group(1),16)
            return index,record(index,name,size)
        def member(fields,name,offset):
            body=records[fields]
            field=re.search(r'LF_MEMBER \[name = `'+name+r'`, Type = (0x[0-9A-Fa-f]+)(?: \(([^)]*)\))?, offset = '+str(offset)+r',',body)
            assert field,(name,offset,body)
            return int(field.group(1),16),field.group(2)
        def complete(index):
            body=records[index]
            forward=re.search(r'forward ref \(-> (0x[0-9A-Fa-f]+)\)',body)
            return int(forward.group(1),16) if forward else index
        i32_id,i32_fields=local('values','std::vector<i32>',24)
        u08_id,u08_fields=local('bytes','std::vector<u08>',24)
        outer_id,outer_fields=local('nested','outer_record',32)
        pointer_id,pointer_fields=local('forward','pointer_record',16)
        string_id,string_fields=local('direct_string','std::basic_string<char>',24)
        implicit_id,implicit_fields=local('implicit_string','implicit_wrapper',24)
        assert complete(member(implicit_fields,'value',0)[0])==string_id
        assert member(string_fields,'data',0)==(0x0670,'char*')
        assert member(string_fields,'capacity',8)==(0x0023,'unsigned __int64')
        assert member(string_fields,'length',16)==(0x0023,'unsigned __int64')
        for variable in ('raw_string','direct_ref','dispatched_ref'):
            symbol=re.search(r'S_LOCAL[^\n]*`'+variable+r'`\n[^\n]*type=(0x[0-9A-Fa-f]+)[^\n]*\n[^\n]*S_DEFRANGE_',symbols)
            assert symbol,variable
            pointer=records[int(symbol.group(1),16)]
            assert 'LF_POINTER' in pointer and 'kind = ptr64' in pointer,pointer
            assert ('mode = ref' in pointer)==(variable!='raw_string'),pointer
            pointed_id=int(re.search(r'referent = (0x[0-9A-Fa-f]+)',pointer).group(1),16)
            if 'LF_MODIFIER' in records[pointed_id]:
                pointed_id=int(re.search(r'referent = (0x[0-9A-Fa-f]+)',records[pointed_id]).group(1),16)
            assert complete(pointed_id)==string_id,pointer
        pool_id,pool_fields=local('pool','slot_pool<i32>',48)
        slots_fields=record(complete(member(pool_fields,'slots',0)[0]),'std::vector<std::optional<i32>>',24)
        free_fields=record(complete(member(pool_fields,'free_slots',24)[0]),'std::vector<usize>',24)
        assert member(slots_fields,'length',16)==(0x0023,'unsigned __int64')
        assert member(free_fields,'length',16)==(0x0023,'unsigned __int64')
        assert i32_id!=u08_id
        for fields,code,spelling in ((i32_fields,0x0674,'int*'),(u08_fields,0x0620,'unsigned char*')):
            assert member(fields,'data',0)==(code,spelling)
            assert member(fields,'capacity',8)==(0x0023,'unsigned __int64')
            assert member(fields,'length',16)==(0x0023,'unsigned __int64')
        inner_id=complete(member(outer_fields,'inner',4)[0])
        inner_fields=record(inner_id,'inner_record',4)
        assert member(inner_fields,'number',0)==(0x0074,'int')
        assert complete(member(outer_fields,'data',8)[0])==i32_id
        pointer=records[member(pointer_fields,'data',0)[0]]
        assert 'LF_POINTER' in pointer and 'kind = ptr64' in pointer,pointer
        pointed_id=int(re.search(r'referent = (0x[0-9A-Fa-f]+)',pointer).group(1),16)
        pointed=records[pointed_id]
        if 'LF_MODIFIER' in pointed:
            pointed=records[int(re.search(r'referent = (0x[0-9A-Fa-f]+)',pointed).group(1),16)]
        assert '`unsupported_record`' in pointed and 'forward ref' in pointed and 'sizeof 0' in pointed and 'field list: <no type>' in pointed,pointed
        assert not re.search(r'S_LOCAL[^\n]*`unsupported`',symbols),symbols
        assert not any('`unsupported_record`' in record and 'LF_CLASS' in record and 'forward ref' not in record for record in records.values())
        lines=subprocess.check_output([pdbutil,'dump','-l','--modi=0',str(pdb)],text=True,timeout=30)
        assert '.cbi.source-' not in lines,lines
        print('PASS native PDB typed vector specializations, exact nested member type indices and real stack defranges')
    else:
        print('PASS executable; native CodeView check is Windows-only')
