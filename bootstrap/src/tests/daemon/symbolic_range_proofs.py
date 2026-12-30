"""Native byte-range proofs: runtime lengths retain their symbolic storage identity."""
import json
import pathlib
import subprocess
import sys
import tempfile

compiler=pathlib.Path(sys.argv[1]).resolve()
provider=pathlib.Path(__file__).resolve().parents[4]/"libs/clib/main.cb"
manifest='''version: "2026.12"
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
  clib:
    type: interface
    entry: '''+json.dumps(provider.as_posix())+"\n"
header="include <clib>; import <clib>;\n"
fill=header+'''fn main(i32 argc, char** argv) -> i32 {
    if (argc < 2) { return 0; }
    usize count = (usize)argc;
    mut u08* bytes = (mut u08*)clib::malloc(count);
    if (bytes == nullptr) { return 0; }
    for (usize index = 0; index < count; ++index) { new u08(void) @ (bytes + index); }
    clib::memset(bytes, 7, count);
    usize index = (usize)(argc - 1);
    if (index >= count) { clib::abort(); }
    u08 observed = bytes[index];
    for (usize index = 0; index < count; ++index) { discard $bytes[index]; }
    clib::free(bytes);
    return (i32)observed - 7;
}
'''
partial=fill.replace('usize count = (usize)argc;','usize count = (usize)argc;\n    usize capacity = count + 1;\n    if (count >= capacity) { return 0; }').replace('clib::malloc(count)','clib::malloc(capacity)').replace('index < count; ++index) { new','index < capacity; ++index) { new').replace('index < count; ++index) { discard','index < capacity; ++index) { discard')
copy=fill.replace('    clib::memset(bytes, 7, count);','''    mut u08* source = (mut u08*)clib::malloc(count);
    if (source == nullptr) {
        for (usize index = 0; index < count; ++index) { discard $bytes[index]; }
        clib::free(bytes);
        return 0;
    }
    for (usize index = 0; index < count; ++index) { new u08(void) @ (source + index); }
    clib::memset(source, 7, count);
    clib::memcpy(bytes, source, count);
    i32 comparison = clib::memcmp(bytes, source, count);
    for (usize index = 0; index < count; ++index) { discard $source[index]; }
    clib::free(source);''').replace('return (i32)observed - 7;','if (comparison != 0) { return 2; } return (i32)observed - 7;')
stack=header+'''fn main(i32 argc, char** argv) -> i32 {
    if (argc < 1 || argc > 16) { return 0; }
    u08[16] bytes;
    usize count = (usize)argc;
    clib::memset(&bytes[0], 4, count);
    return (i32)bytes[0] - 4;
}
'''
large=fill.replace('usize count = (usize)argc;','usize count = 8192;').replace('usize index = (usize)(argc - 1);','usize index = 8191;')
cases={
    'runtime_full_fill':(fill,None),
    'runtime_partial_fill':(partial,None),
    'runtime_copy_and_compare':(copy,None),
    'runtime_uninitialized_copy':(copy.replace('clib::memset(source, 7, count);',''), 'initialized'),
    'runtime_outside_initialized_prefix':(partial.replace('u08 observed = bytes[index];','u08 observed = bytes[count];'),'initialized'),
    'runtime_copy_too_large':(copy.replace('clib::memcpy(bytes, source, count);','clib::memcpy(bytes, source, count + 1);'),'fits within this storage range'),
    'runtime_bounded_stack_fill':(stack,None),
    'large_exact_fill_without_unrolling':(large,None),
}
for name,(source,diagnostic) in cases.items():
    with tempfile.TemporaryDirectory(prefix='symbolic-range-'+name) as tmp:
        p=pathlib.Path(tmp);(p/'main.cb').write_text(source);(p/'cinnabar.yaml').write_text(manifest)
        result=subprocess.run([str(compiler),'--batch','build',str(p/'cinnabar.yaml'),'app'],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        artifact=p/'.build/proof'/('app.exe' if sys.platform=='win32' else 'app')
        if diagnostic:
            assert result.returncode!=0 and 'CAT1010' in result.stdout and diagnostic in result.stdout,(name,result.stdout)
            assert not artifact.exists(),name
        else:
            assert result.returncode==0,(name,result.stdout)
            assert subprocess.run([str(artifact),'one','two'],timeout=10).returncode==0,name
        print(name,'PASS',flush=True)
