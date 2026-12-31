"""Provisional borrowed native C-string proof, not a blanket char pointer assumption."""
from pathlib import Path
import subprocess
import struct
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
manifest='''version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
base='''extern "intrinsic" {
    fn abstract_observe_cstring(mut char* text);
    fn abstract_observe_cstring(mut char* text, usize length, bool first);
    fn abstract_read_cstring(char* text);
}
extern "C" abstract fn puts(char* text) -> i32 {
    abstract_read_cstring(text);
    return puts(text);
}
extern "C" abstract fn unrelated() -> i32 { return unrelated(); }
'''
producer='''extern "C" abstract fn strerror(i32 code) -> mut char* {
    mut char* text = strerror(code);
    if (text == nullptr) { return text; }
    abstract_observe_cstring(text);
    return text;
}
'''
borrow='''extern "C" abstract fn borrow_text(mut char* source) -> mut char* {
    mut char* text = borrow_text(source);
    if (text == nullptr) { return text; }
    abstract_observe_cstring(text, 3, true);
    return text;
}
'''
heap='''abstract #memory memory;
extern "C" abstract fn malloc(usize size) -> mut void* {
    mut void* ptr = malloc(size);
    if (ptr == nullptr) { return ptr; }
    memory += { ptr, size };
    return ptr;
}
extern "C" abstract fn free(mut void* ptr) {
    free(ptr);
    if (ptr == nullptr) { return; }
    memory -= ptr;
}
'''
wrapper='fn get_name(i32 code) -> mut char* { return strerror(code); }\n'
length_model='''extern "intrinsic" fn abstract_observe_cstring_length(char* text, usize actual);
extern "intrinsic" fn abstract_read_bytes(void* source, usize size);
extern "C" abstract fn strlen(char* text) -> usize {
    abstract_read_cstring(text);
    usize actual = strlen(text);
    abstract_observe_cstring_length(text, actual);
    return actual;
}
extern "C" abstract fn write(i32 fd, void* buffer, usize count) -> i64 {
    abstract_read_bytes(buffer, count);
    return write(fd, buffer, count);
}
fn get_size(char* text) -> usize { return strlen(text); }
'''
known=producer.replace('abstract_observe_cstring(text);','abstract_observe_cstring(text, 3, true);').replace('strerror','known_text')
weak=known.replace('3, true','3, false')
use='mut char* text = strerror(2); if (text == nullptr) { return 0; } '
specified=use.replace('strerror','known_text')
def entry(body): return 'fn main(i32 argc, char** argv) -> i32 { '+body+' }\n'
checks={
    'existential': (producer+entry(use+'discard puts(text); discard *text; return 0;'),None),
    'alias_preserved': (producer+entry(use+'char* alias = text; discard puts(alias); discard puts(text); return 0;'),None),
    'user_wrapper': (producer+wrapper+entry(use.replace('strerror','get_name')+'discard puts(text); return 0;'),None),
    'may_alias_existing_storage': (borrow+entry('mut char[4] bytes; mut char* text = borrow_text(&bytes[0]); if (text == nullptr) { return 0; } discard puts(text); return 0;'),None),
    'aliasing_mutation_invalidates': (borrow+entry('mut char[4] bytes; mut char* text = borrow_text(&bytes[0]); if (text == nullptr) { return 0; } bytes[3]=(char)65; discard puts(text); return 0;'),'live readable storage'),
    'known_stack_alias_mutation': (borrow+entry('mut char[4] bytes; mut char* text = borrow_text(&bytes[0]); if (text == nullptr) { return 0; } if (text == &bytes[0]) { bytes[3]=(char)65; discard puts(text); } return 0;'),'live readable storage'),
    'known_heap_alias_release': (heap+borrow+entry('mut void* storage=malloc(4); if (storage == nullptr) { return 0; } mut char* input=(mut char*)storage; mut char* text=borrow_text(input); if (text == nullptr) { free(storage); return 0; } if (text == input) { free(storage); discard puts(text); return 0; } free(storage); return 0;'),'live readable storage'),
    'unexposed_automatic_mutation_preserves': (producer+entry('mut i32 local=0; '+use+'local=42; discard puts(text); return local-42;'),None),
    'alias_scope_ends': (borrow+entry('mut char* text=nullptr; { mut char[4] bytes; text=borrow_text(&bytes[0]); } if (text == nullptr) { return 0; } discard puts(text); return 0;'),'live readable storage'),
    'no_fabricated_disjointness': (borrow+entry('mut char[4] bytes; mut char* text = borrow_text(&bytes[0]); if (text == nullptr) { return 0; } if (text == &bytes[0]) { return (i32)text[99]; } return 0;'),'outside the proven region'),
    'runtime_length_zero': (producer+length_model+entry(use+'usize size=get_size(text); if (text[size] != 0) { return (i32)text[99]; } return 0;'),None),
    'runtime_length_extent': (producer+length_model+entry(use+'usize size=strlen(text); discard write(1,text,size+1); return 0;'),None),
    'runtime_length_oob': (producer+length_model+entry(use+'usize size=strlen(text); discard text[size+1]; return 0;'),'pointer offset'),
    'runtime_length_extent_oob': (producer+length_model+entry(use+'usize size=strlen(text); discard write(1,text,size+2); return 0;'),'borrowed string representation'),
    'guarded_suffix_length_zero': (producer+length_model+entry(use+'usize base_length=strlen(text); if (base_length<2) { return 0; } char* suffix=text+2; usize size=get_size(suffix); if (suffix[size] != 0 || text[size+2] != 0) { return (i32)suffix[99]; } return 0;'),None),
    'guarded_suffix_extent': (producer+length_model+entry(use+'usize base_length=strlen(text); if (base_length<2) { return 0; } char* suffix=text+2; usize size=strlen(suffix); discard write(1,suffix,size+1); return 0;'),None),
    'suffix_wrong_base_oob': (producer+length_model+entry(use+'usize base_length=strlen(text); if (base_length<2) { return 0; } char* suffix=text+2; usize size=strlen(suffix); discard suffix[size+1]; return 0;'),'pointer offset'),
    'weak_first_actual_zero': (weak+length_model+entry(specified+'usize size=strlen(text); if (text[size] != 0) { return (i32)text[99]; } return 0;'),None),
    'weak_does_not_equal_bound': (weak+length_model+entry(specified+'usize size=strlen(text); if (size != 3) { return (i32)text[99]; } return 0;'),'pointer offset'),
    'weak_suffix_actual_zero': (weak+length_model+entry(specified+'char* suffix=text+2; usize size=strlen(suffix); if (suffix[size] != 0) { return (i32)suffix[99]; } return 0;'),None),
    'forged_length_result': (producer+length_model.replace('abstract_observe_cstring_length(text, actual);','abstract_observe_cstring_length(text, actual+1);')+entry(use+'discard strlen(text); return 0;'),'actual observed native result'),
    'length_without_read': (producer+length_model.replace('    abstract_read_cstring(text);','')+entry(use+'discard strlen(text); return 0;'),'pre-observation read'),
    'length_keep_old_observation': (producer+length_model+entry(use+'usize first=strlen(text); usize second=strlen(text); if (text[first] != 0 || text[second] != 0) { return (i32)text[99]; } return 0;'),None),
    'not_marked': (producer.replace('abstract_observe_cstring(text);','')+entry(use+'discard puts(text); return 0;'),'terminator'),
    'nullable': (producer+entry('discard puts(strerror(2)); return 0;'),'terminator'),
    'unknown_offset': (producer+entry(use+'discard puts(text+1); return 0;'),'offset may exceed'),
    'known_offset': (known+entry(specified+'discard puts(text+2); discard text[3]; return 0;'),None),
    'known_terminator': (known+entry(specified+'if (text[3] != 0) { return (i32)text[99]; } return 0;'),None),
    'known_first': (known+entry(specified+'if (text[0] == 0) { return (i32)text[99]; } return 0;'),None),
    'unknown_first': (weak+entry(specified+'if (text[0] == 0) { return (i32)text[99]; } return 0;'),'outside the proven region'),
    'out_of_range': (known+entry(specified+'discard puts(text+4); return 0;'),'offset may exceed'),
    'mutation': (known+entry(specified+'text[0] = (char)0; discard puts(text); return 0;'),'borrowed string terminator'),
    'alias_stale': (producer+entry(use+'char* alias = text; discard unrelated(); discard puts(alias); return 0;'),'live readable storage'),
    'new_producer_invalidates_old': (producer+entry(use+'discard strerror(1); discard puts(text); return 0;'),'live readable storage'),
    'different_address': (producer.replace('abstract_observe_cstring(text);','abstract_observe_cstring(nullptr);')+entry(use+'return 0;'),'observed native return address'),
    'no_null_guard': (producer.replace('if (text == nullptr) { return text; }','')+entry('discard strerror(2); return 0;'),'fresh non-null borrowed'),
    'runtime_intrinsic': (entry('abstract_read_cstring("a"); return 0;'),'only valid in an abstract contract'),
    'not_every_char_pointer': (entry('char value = (char)65; discard puts(&value); return 0;'),'terminator'),
}
# Native sizes use the target's full mathematical unsigned domain, not
# the checker's narrower signed interval projection. These never execute
# fantastically large reads; they verify the boundary relation statically.
maximum=str((1 << (struct.calcsize("P") * 8))-1)
near_max=str(int(maximum)-1)
near_max_minus_two=str(int(maximum)-2)
checks.update({
    'strlen_cannot_be_usize_max': (producer+length_model+entry(use+f'usize size=strlen(text); if (size == {maximum}) {{ return (i32)text[99]; }} return 0;'),None),
    'extent_plus_one_cannot_wrap': (producer+length_model+entry(use+'usize size=strlen(text); if (size+1 == 0) { return (i32)text[99]; } return 0;'),None),
    'near_usize_max_exact_terminator_and_extent': (producer+length_model+entry(use+f'usize size=strlen(text); if (size != {near_max}) {{ return 0; }} if (text[size] != 0) {{ return (i32)text[99]; }} discard write(1,text,size+1); return 0;'),None),
    'near_usize_max_excess_read': (producer+length_model+entry(use+f'usize size=strlen(text); if (size != {near_max_minus_two}) {{ return 0; }} discard write(1,text,size+2); return 0;'),'borrowed string representation'),
    'explicit_unrepresentable_terminated_extent': (known.replace('3, true',maximum+', true')+entry(specified+'return 0;'),'zero byte may exceed the size type'),
    'length_only_copy': (producer+length_model+entry(use+'usize size=strlen(text); discard write(1,text,size); return 0;'),None),
})
with tempfile.TemporaryDirectory(prefix='abstract-cstring-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    for key,(source,expected) in checks.items():
        (path/'main.cb').write_text(base+source)
        result=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
        diagnostic=result.stdout+result.stderr
        assert (result.returncode==0 if expected is None else result.returncode!=0 and expected in diagnostic),(key,diagnostic)
        print(key,'PASS',flush=True)
    if sys.platform.startswith('linux'):
        (path/'main.cb').write_text(base+producer+wrapper+length_model+entry(use.replace('strerror','get_name')+'usize size=get_size(text); if (text[size] != 0) { return 1; } discard write(1,text,size+1); return 0;'))
        result=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
        assert result.returncode==0,result.stdout+result.stderr
        executed=subprocess.run([path/'.build/checked/app'],capture_output=True,timeout=10)
        assert executed.returncode==0 and len(executed.stdout)>1 and executed.stdout.endswith(b'\x00'),executed
        print('native get_name + strlen + write PASS',flush=True)
