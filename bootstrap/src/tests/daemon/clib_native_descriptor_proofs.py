"""Actual Linux ABI descriptor ownership and lifecycle proof witnesses."""
from pathlib import Path
import platform
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
repo=Path(__file__).resolve().parents[4]
if not sys.platform.startswith('linux') or platform.machine().lower() not in ('x86_64','amd64'):
    print('Linux x86_64 descriptor fixture skipped on other target')
    raise SystemExit(0)
manifest=f'''version: "2026.12"
defaults:
  profile: checked
  platform: native
platforms:
  native:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - "{(repo / 'libs').as_posix()}"
'''
base='include <clib>;\nimport <clib>;\n'
def entry(body): return base+'fn main(i32 argc, char** argv) -> i32 { '+body+' }\n'
acquire='i32 fd=clib::open("native-descriptor.txt", 577, (u32)420); if (fd < 0) { return 1; } '
valid=entry(acquire+'i64 count=clib::write(fd,"abc",3); discard clib::lseek(fd,0,0); clib::close(fd); if (count != 3) { return 2; } return 0;')
readonly='i32 fd=clib::open("native-descriptor.txt", 0, (u32)0); if (fd < 0) { return 1; } '
byte_storage='mut void* storage=clib::malloc(1); if (storage == nullptr) { return 0; } mut u08* bytes=(mut u08*)storage; new u08(void) @ (bytes); '
byte_cleanup='discard $*bytes; clib::free(storage); '
read_valid=entry(acquire.replace('577','578')+'''i64 count=clib::write(fd,"abc",3);
    discard clib::lseek(fd,0,0);
    mut void* storage=clib::malloc(1);
    if (storage == nullptr) { clib::close(fd); return 1; }
    mut u08* bytes=(mut u08*)storage;
    new u08(void) @ (bytes);
    i64 received=clib::read(fd,bytes,1);
    i32 result=2;
    if (received == 1) { result=(i32)*bytes-97; }
    discard $*bytes; clib::free(storage); clib::close(fd);
    if (count != 3) { return 3; }
    return result;''')
cases={
    'owned_valid':(valid,None),
    'read_actual_valid':(read_valid,None),
    'read_success_initializes':(entry(byte_storage+'i64 count=clib::read(0,bytes,1); if (count==1) { discard *bytes; } '+byte_cleanup+'return 0;'),None),
    'read_converted_count_wrapper':(base+'fn transfer(mut void* buffer, usize count) -> usize { i64 actual=clib::read(0,buffer,count); if (actual<0) { return 0; } return (usize)actual; }\nfn main(i32 argc, char** argv) -> i32 { '+byte_storage+'usize count=transfer(bytes,1); if (count==1) { discard *bytes; discard clib::write(1,bytes,count); } '+byte_cleanup+'return 0; }',None),
    'read_converted_count_guard_required':(base+'fn transfer(mut void* buffer, usize count) -> usize { i64 actual=clib::read(0,buffer,count); if (actual<0) { return 0; } return (usize)actual; }\nfn main(i32 argc, char** argv) -> i32 { '+byte_storage+'usize count=transfer(bytes,1); discard *bytes; '+byte_cleanup+'return 0; }','initialized'),
    'read_ignored_uninitialized':(entry(byte_storage+'discard clib::read(0,bytes,1); discard *bytes; '+byte_cleanup+'return 0;'),'initialized'),
    'read_failure_forgets':(entry(byte_storage.replace('u08(void)','u08(42)')+'i64 count=clib::read(-1,bytes,1); if (count<0) { discard *bytes; } '+byte_cleanup+'return 0;'),'initialized'),
    'read_oob':(entry(byte_storage+'discard clib::read(0,bytes,2); '+byte_cleanup+'return 0;'),'writable byte count exceeds'),
    'read_raw_backing_not_lifetime':(entry(byte_storage.replace('new u08(void) @ (bytes); ','')+'discard clib::read(0,bytes,1); clib::free(storage); return 0;'),'live byte objects'),
    'read_readonly':(entry('discard clib::read(0,(mut void*)"abc",1); return 0;'),'readonly qualification'),
    'read_zero_null':(entry('discard clib::read(-1,nullptr,0); return 0;'),None),
    'read_writeonly_resource':(entry(acquire+byte_storage.replace('return 0;','clib::close(fd); return 0;')+'discard clib::read(fd,bytes,1); '+byte_cleanup+'clib::close(fd); return 0;'),'requested access mode'),
    'read_count_not_exceed_request':(entry(byte_storage+'i64 count=clib::read(0,bytes,1); if (count>1) { return (i32)bytes[99]; } '+byte_cleanup+'return 0;'),None),
    'wrapper_ownership_transfer':(base+'fn acquire() -> i32 { return clib::open("native-descriptor.txt",577,(u32)420); }\nfn release(i32 fd) { clib::close(fd); }\nfn main(i32 argc, char** argv) -> i32 { i32 fd=acquire(); if (fd==-1) { return 0; } release(fd); return 0; }',None),
    'owned_member_destructor':(base+'class owner { i32 fd; fn owner() : this.fd=clib::open("native-descriptor.txt",577,(u32)420) {} fn ~owner() { if (this.fd!=-1) { clib::close(this.fd); } } };\nfn main(i32 argc, char** argv) -> i32 { owner value; return 0; }',None),
    'opath_no_data_access':(entry(acquire.replace('577','2097152')+'discard clib::write(fd,"x",1); clib::close(fd); return 0;'),'requested access mode'),
    'double_close':(entry(acquire+'clib::close(fd); clib::close(fd); return 0;'),'live owned native scalar resource identity'),
    'alias_double_close':(entry(acquire+'i32 alias=fd; clib::close(alias); clib::close(fd); return 0;'),'live owned native scalar resource identity'),
    'stale_write':(entry(acquire+'clib::close(fd); discard clib::write(fd,"abc",3); return 0;'),'live identity'),
    'stale_seek':(entry(acquire+'clib::close(fd); discard clib::lseek(fd,0,0); return 0;'),'live identity'),
    'readonly_write':(entry(readonly+'discard clib::write(fd,"abc",3); clib::close(fd); return 0;'),'requested access mode'),
    'leak':(entry(acquire+'return 0;'),'owned native scalar resource unreleased'),
    'raw_close':(entry('clib::close(1); return 0;'),'live owned native scalar resource identity'),
    'raw_failure_write':(entry('discard clib::write(-1,"x",1); return 0;'),None),
    'extra_variadic_argument':(entry('discard clib::open("native-descriptor.txt",577,(u32)420,(i32)0); return 0;'),'explicitly modeled arguments'),
    'numeric_reuse_not_owner':(entry(acquire+'if (fd==3) { clib::close(3); return 0; } clib::close(fd); return 0;'),'live owned native scalar resource identity'),
    'closed_generation_not_revived':(entry(acquire+'i32 alias=fd; clib::close(fd); '+acquire.replace('fd=','next=').replace('fd <','next <')+'clib::close(next); clib::close(alias); return 0;'),'live owned native scalar resource identity'),
}
with tempfile.TemporaryDirectory(prefix='actual-clib-descriptor-') as name:
    root=Path(name); (root/'cinnabar.yaml').write_text(manifest)
    for key,(source,expected) in cases.items():
        (root/'main.cb').write_text(source)
        checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
        output=checked.stdout+checked.stderr
        assert (checked.returncode==0 if expected is None else checked.returncode!=0 and expected in output),(key,output)
        print(key,'PASS',flush=True)
    (root/'main.cb').write_text(valid)
    built=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
    assert built.returncode==0,built.stdout+built.stderr
    artifact=list((root/'.build').rglob('app'));assert len(artifact)==1,artifact
    executed=subprocess.run([artifact[0]],cwd=root,capture_output=True,timeout=10)
    assert executed.returncode==0 and (root/'native-descriptor.txt').read_bytes()==b'abc',executed
    print('actual native variadic open/write/lseek/close PASS',flush=True)
    (root/'main.cb').write_text(read_valid)
    built=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
    assert built.returncode==0,built.stdout+built.stderr
    executed=subprocess.run([artifact[0]],cwd=root,capture_output=True,timeout=10)
    assert executed.returncode==0 and (root/'native-descriptor.txt').read_bytes()==b'abc',executed
    print('actual native file read prefix PASS',flush=True)
