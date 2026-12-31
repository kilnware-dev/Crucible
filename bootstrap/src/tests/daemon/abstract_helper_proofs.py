"""Reusable lexical proof-only helpers with no runtime entry point."""
from pathlib import Path
import subprocess
import sys
import tempfile
import os
import shutil

compiler=Path(sys.argv[1]).resolve()
manifest='''version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
  development:
    optimization: O0
    proofs: false
targets:
  app:
    type: executable
    entry: main.cb
'''
base='''extern "intrinsic" {
    fn abstract_observe_cstring(mut char* text);
    fn abstract_read_cstring(char* text);
    fn abstract_observe_cstring_length(char* text, usize actual);
}
abstract fn terminated_helper(mut char* text) {
    abstract_observe_cstring(text);
}
abstract fn composed_terminated(mut char* text) {
    terminated_helper(text);
}
abstract fn require_text(char* text) {
    abstract_read_cstring(text);
}
abstract fn bind_text_length(char* text, usize actual) {
    abstract_observe_cstring_length(text, actual);
}
'''
models='''extern "C" abstract fn strerror(i32 code) -> mut char* {
    mut char* text=strerror(code);
    if (text==nullptr) { return text; }
    composed_terminated(text);
    return text;
}
extern "C" abstract fn getenv(char* name) -> mut char* {
    require_text(name);
    mut char* text=getenv(name);
    if (text==nullptr) { return text; }
    terminated_helper(text);
    return text;
}
extern "C" abstract fn strlen(char* text) -> usize {
    require_text(text);
    usize actual=strlen(text);
    bind_text_length(text,actual);
    return actual;
}
'''
def entry(body): return 'fn main(i32 argc, char** argv) -> i32 { '+body+' }\n'
use='mut char* text=strerror(2); if(text==nullptr){return 0;} usize size=strlen(text); if(text[size]!=0){return (i32)text[99];} '
valid=base+models+entry(use+'mut char* other=getenv("CINNABAR_HELPER_TEST"); if(other==nullptr){return 0;} if(strlen(other)==0){return 1;} return 0;')
checks={
    'two_native_implementations':(valid,None),
    'ordinary_call':(base+entry('terminated_helper(nullptr); return 0;'),'only callable inside an abstract body'),
    'ordinary_address':(base+entry('(fn(mut char*) -> void)* address=&terminated_helper; return 0;'),'no callable address'),
    'ordinary_nested_call':(base+'fn ordinary(mut char* text) { terminated_helper(text); }\n'+entry('ordinary(nullptr); return 0;'),'only callable inside an abstract body'),
    'no_observation':(base+models.replace('mut char* text=strerror(code);','mut char* text=nullptr; composed_terminated(text);')+entry('discard strerror(2); return 0;'),'observed native return address'),
    'forged_result_address':(base+models.replace('composed_terminated(text);','composed_terminated(nullptr);')+entry('discard strerror(2); return 0;'),'observed native return address'),
    'precondition_propagates':(base+models+entry('char value=(char)65; discard strlen(&value); return 0;'),'terminator'),
    'no_precondition_marker':(base+models.replace('    require_text(text);','')+entry('discard strlen("abc"); return 0;'),'pre-observation read'),
    'path_local_precondition':(base+'''abstract fn conditional_require(char* text,bool enabled) { if (enabled) { require_text(text); } }
    extern "C" abstract fn probe(char* text,bool enabled) -> usize {
        conditional_require(text,enabled); usize actual=probe(text,enabled); bind_text_length(text,actual); return actual;
    }'''+entry('discard probe("a",argc>0); return 0;'),'pre-observation read'),
    'wrong_native_source':(base+'''extern "C" abstract fn probe(char* first,char* second) -> usize {
        require_text(first); usize actual=probe(first,second); bind_text_length(second,actual); return actual;
    }'''+entry('discard probe("a","b"); return 0;'),'pre-observation read'),
    'no_second_native_call':(base+'extern "C" fn unrelated(i32 value) -> i32;\nabstract fn invalid_helper() { discard unrelated(0); }\n'+models.replace('composed_terminated(text);','invalid_helper(); composed_terminated(text);')+entry('discard strerror(2); return 0;'),'outside the initial proof model'),
    'recursive_helper':(base.replace('    terminated_helper(text);','    composed_terminated(text);')+models+entry('discard strerror(2); return 0;'),'finite lexical abstract calling context'),
    'helper_returns_value':('abstract fn value() -> i32 { return 1; }\n'+entry('return 0;'),'abstract proof helper'),
    'helper_no_body':('abstract fn missing();\n'+entry('return 0;'),'abstract proof helper'),
}
with tempfile.TemporaryDirectory(prefix='abstract-helper-proof-') as name:
    root=Path(name); (root/'cinnabar.yaml').write_text(manifest)
    for key,(source,expected) in checks.items():
        (root/'main.cb').write_text(source)
        checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
        output=checked.stdout+checked.stderr
        assert (checked.returncode==0 if expected is None else checked.returncode!=0 and expected in output),(key,output)
        print(key,'PASS',flush=True)
    # An exported helper can live in a different source file/module;
    # ordinary source import visibility, not a runtime symbol, binds it.
    exported=base.replace('abstract fn ','export abstract fn ')
    (root/'helpers.cb').write_text(exported)
    (root/'main.cb').write_text('include "helpers.cb";\nimport "helpers.cb";\n'+models+entry(use+'return 0;'))
    checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
    assert checked.returncode==0,checked.stdout+checked.stderr
    print('source-imported proof helper PASS',flush=True)
    # Disabling proofs may omit native contract execution, but does not
    # turn a proof-only helper into a runtime function or callable address.
    (root/'cinnabar.yaml').write_text(manifest.replace('profile: checked','profile: development'))
    (root/'main.cb').write_text(checks['ordinary_call'][0])
    checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
    assert checked.returncode!=0 and 'only callable inside an abstract body' in checked.stdout+checked.stderr,(checked.stdout,checked.stderr)
    print('ordinary runtime call rejected with proofs disabled PASS',flush=True)
    if sys.platform.startswith('linux'):
        for profile in ('checked','development'):
            (root/'cinnabar.yaml').write_text(manifest.replace('profile: checked','profile: '+profile))
            (root/'main.cb').write_text(valid)
            built=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=root,text=True,capture_output=True,timeout=60)
            assert built.returncode==0,built.stdout+built.stderr
            artifact=list((root/'.build'/profile).rglob('app'));assert len(artifact)==1,artifact
            env=dict(os.environ,CINNABAR_HELPER_TEST='helper-value')
            actual=subprocess.run([artifact[0]],env=env,capture_output=True,timeout=10)
            assert actual.returncode==0,actual
            nm=shutil.which('nm') or shutil.which('llvm-nm')
            if nm:
                symbols=subprocess.run([nm,str(artifact[0])],capture_output=True,check=True).stdout
                for helper in (b'terminated_helper',b'composed_terminated',b'require_text',b'bind_text_length'):
                    assert helper not in symbols,(profile,helper,symbols)
            print('actual native '+profile+' workflow, no helper symbols PASS',flush=True)
