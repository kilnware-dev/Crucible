"""Differential checks of the actual generated startup-to-CRT-entry projection."""
from pathlib import Path
import os, subprocess, sys, tempfile

compiler=Path(sys.argv[1]).resolve()
manifest="""version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    proofs: true
    optimization: O0
targets:
  app:
    type: executable
    entry: main.cb
"""
cases=[
    ("closed-startup-then-entry", """
fn step(i32* source) -> i32 {
    i32 local=*source;
    if (local==0) { return 1; }
    return local+1;
}
fn initialize() -> i32 {
    i32 count=0;
    for (usize index=0; index<48; ++index) { count=step(&count); }
    return count;
}
mut i32 initialized=initialize();
fn main(i32 argc, char** argv) -> i32 {
    if (initialized!=48) { i32* bad=nullptr; discard *bad; }
    if (argc>1) { discard argv[1][0]; }
    return 0;
}
""", None, False),
    ("published-stale-startup-alias", """
fn stale() -> i32* {
    i32 local=7;
    return &local;
}
i32* saved=stale();
fn main(i32 argc, char** argv) -> i32 { return *saved; }
""", "CAT1010", False),
    ("mutable-native-publication-blocks-collection", """
extern "C" abstract fn retain_slot(mut void* slot) { retain_slot(slot); }
fn initialize() -> i32 {
    i32* slot=nullptr;
    retain_slot(&slot);
    i32 local=7;
    slot=&local;
    slot=nullptr;
    return 9;
}
mut i32 initialized=initialize();
fn main(i32 argc, char** argv) -> i32 {
    if (initialized!=9) { i32* bad=nullptr; discard *bad; }
    return 0;
}
""", None, True),
]
for name,source,diagnostic,publication in cases:
    results=[]
    for disabled in (False,True):
        with tempfile.TemporaryDirectory(prefix="startup-projection-"+name) as tmp:
            root=Path(tmp);(root/"cinnabar.yaml").write_text(manifest);(root/"main.cb").write_text(source)
            env=os.environ.copy();env["CRUCIBLE_STARTUP_ROOT_PROJECTION_TRACE"]="1"
            env.pop("CRUCIBLE_DISABLE_CLOSED_FRAME_PROJECTION",None)
            env.pop("CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION",None)
            if disabled:env["CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION"]="1"
            result=subprocess.run([compiler,"--batch","check","cinnabar.yaml","app"],cwd=root,env=env,
                stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=30)
            results.append(result)
            assert (result.returncode==0 if diagnostic is None else result.returncode!=0 and diagnostic in result.stdout),(name,disabled,result.stdout)
            traces=[line for line in result.stdout.splitlines() if line.startswith("STARTUP_ROOT_PROJECTION regions=")]
            if diagnostic is None:
                assert traces,(name,disabled,result.stdout)
                if publication: assert all("blocked=1" in line for line in traces),(name,disabled,traces)
                else: assert all("blocked=0" in line for line in traces),(name,disabled,traces)
                assert all(f"disabled={int(disabled)}" in line for line in traces),(name,disabled,traces)
    assert bool(results[0].returncode)==bool(results[1].returncode)
    print(name,"PASS",flush=True)


# Actual source-owned global graphs carry a distinct publication receipt. The
# exact aligned release must retain existing provenance/alias history, without
# inventing a native-held mutable container solely by freeing the backing.
repo=Path(__file__).resolve().parents[4]
windows_manifest=manifest.replace('profile: checked','profile: checked\n  platform: windows').replace('profiles:', '''platforms:
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:''').replace('entry: main.cb',f'entry: main.cb\n    library-paths:\n      - "{(repo/"libs").as_posix()}"')
source='''include <clib>; import <clib>;
extern "intrinsic" { template<typename value_t> fn abstract_observe_borrowed_value(mut value_t* pointer); }
extern "C" abstract fn borrow_int(mut i32* source) -> mut i32* {
    mut i32* observed=borrow_int(source);
    abstract_observe_borrowed_value<i32>(observed);
    return observed;
}
extern "C" abstract fn retain_pointer(mut void* address) { retain_pointer(address); }
class owner {
  public:
    fn owner() {
        mut void* old=clib::_aligned_malloc(16,16);
        if (old==nullptr) { clib::abort(); }
        this.storage=old;
        PUBLISH
        clib::_aligned_free(this.storage);
        mut void* fresh=clib::_aligned_malloc(32,16);
        if (fresh==nullptr) { clib::abort(); }
        this.storage=fresh;
    }
    fn ~owner() { clib::_aligned_free(this.storage); }
    mut void* storage;
}
const owner buffer;
fn main(i32 argc,char** argv)->i32 { if(argc>1) { i32 source=7; discard borrow_int(&source); } return 0; }
'''
for label,publication,blocked in [('exclusive_source_global','',False),('actual_native_publication','retain_pointer(this.storage);',True),('native_export_blocks_source_exception','',True)]:
    for disabled in (False,True):
        with tempfile.TemporaryDirectory(prefix='startup-global-projection-') as name:
            root=Path(name); (root/'cinnabar.yaml').write_text(windows_manifest)
            text=source.replace('PUBLISH',publication)
            if label=='native_export_blocks_source_exception': text+='\nexport extern "C" fn native_callback() -> i32 { return 7; }\n'
            (root/'main.cb').write_text(text)
            env=os.environ.copy(); env['CRUCIBLE_STARTUP_ROOT_PROJECTION_TRACE']='1'; env['CRUCIBLE_EXPOSURE_ORIGIN_TRACE']='1'
            env.pop('CRUCIBLE_DISABLE_CLOSED_FRAME_PROJECTION',None); env.pop('CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION',None)
            if disabled: env['CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION']='1'
            result=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=30)
            assert result.returncode==0,(label,disabled,result.stdout)
            traces=[line for line in result.stdout.splitlines() if line.startswith('STARTUP_ROOT_PROJECTION regions=')]
            witnesses=[line for line in result.stdout.splitlines() if line.startswith('STARTUP_PUBLICATION_WITNESS ')]
            assert traces and witnesses,(label,disabled,result.stdout)
            assert all(f'blocked={int(blocked)}' in line and f'disabled={int(disabled)}' in line for line in traces),(label,disabled,traces,witnesses)
            if label in ('exclusive_source_global','native_export_blocks_source_exception'):
                assert all('source=1' in line and 'blocked=0 root_exposed=0 root_blocked=0' in line for line in witnesses),(label,witnesses)
            else: assert any('source=0 exposed=1 blocked=1' in line for line in witnesses),(label,witnesses)
    print(label,'PASS',flush=True)
# An old allocation identity still named by a surviving source-global alias
# must remain stale even after the owning field receives a fresh allocation.
stale=source.replace('this.storage=old;','this.storage=old; this.stale=old;').replace('mut void* storage;','mut void* storage; mut void* stale;').replace('PUBLISH','')
stale=stale.replace('if(argc>1) { i32 source=7; discard borrow_int(&source); } return 0;','if(argc>1) { i32 source=7; discard borrow_int(&source); } new i32(7) @ ((mut i32*)buffer.stale); return 0;')
for disabled in (False,True):
    with tempfile.TemporaryDirectory(prefix='startup-global-stale-resource-') as name:
        root=Path(name); (root/'cinnabar.yaml').write_text(windows_manifest); (root/'main.cb').write_text(stale)
        env=os.environ.copy(); env['CRUCIBLE_STARTUP_ROOT_PROJECTION_TRACE']='1'
        env.pop('CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION',None); env.pop('CRUCIBLE_DISABLE_CLOSED_FRAME_PROJECTION',None)
        if disabled: env['CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION']='1'
        result=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=30)
        assert result.returncode!=0 and 'CAT1010' in result.stdout,(disabled,result.stdout)
        traces=[line for line in result.stdout.splitlines() if line.startswith('STARTUP_ROOT_PROJECTION regions=')]
        assert traces and all('blocked=0' in line and f'disabled={int(disabled)}' in line for line in traces),(disabled,result.stdout)
print('published_stale_resource_alias','PASS',flush=True)

# A function called main with the same spelling/signature in an object
# target has no executable CRT entry transition and is not collected here.
for has_startup in (False,True):
    for disabled in (False,True):
        with tempfile.TemporaryDirectory(prefix='startup-nonhosted-') as name:
            root=Path(name); (root/'cinnabar.yaml').write_text(manifest.replace('type: executable','type: object'))
            initializer='fn initialize()->i32 { i32 value=7; return value; } const i32 stored=initialize(); ' if has_startup else ''
            (root/'main.cb').write_text(initializer+'export fn main(i32 argc,char** argv)->i32 { return 0; }')
            env=os.environ.copy(); env['CRUCIBLE_STARTUP_ROOT_PROJECTION_TRACE']='1'; env.pop('CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION',None)
            if disabled: env['CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION']='1'
            result=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=30)
            assert 'STARTUP_ROOT_PROJECTION regions=' not in result.stdout,result.stdout
            # Existing object initializers lack a checked executable startup
            # context. The new collector must not make that rejected case pass.
            if has_startup: assert result.returncode!=0 and 'global access requires a checked program initialization context' in result.stdout,result.stdout
            else: assert result.returncode==0,result.stdout
print('nonhosted_main_has_no_root_projection','PASS',flush=True)

# Preserve a checked latent scalar relation whose two immutable endpoints
# actually survive as source-global values across the startup/entry boundary.
relation_source='''extern "C" abstract fn native_code()->u32 { return native_code(); }
enum class selected_kind : u08 { selected, other }
fn classify(u32 code)->selected_kind {
    switch(code) { case 2: fallthrough; case 3: fallthrough; case 6: return selected_kind::selected; }
    return selected_kind::other;
}
class saved_classification {
 public:
    fn saved_classification() { this.code=native_code(); this.kind=classify(this.code); }
    u32 code;
    selected_kind kind;
}
const saved_classification saved;
fn main(i32 argc,char** argv)->i32 {
    if(saved.kind==selected_kind::selected) { if(BAD) { i32* bad=nullptr; discard *bad; } }
    return 0;
}
'''
for label,bad,accepted in [('source_global_scalar_relation','saved.code!=3 && saved.code!=2 && saved.code!=6',True),
                           ('source_global_scalar_relation_bad_case','saved.code==6',False)]:
    for disabled in (False,True):
        with tempfile.TemporaryDirectory(prefix='startup-global-relation-') as name:
            root=Path(name); (root/'cinnabar.yaml').write_text(manifest); (root/'main.cb').write_text(relation_source.replace('BAD',bad))
            env=os.environ.copy(); env['CRUCIBLE_STARTUP_ROOT_PROJECTION_TRACE']='1'; env['CRUCIBLE_PROOF_SCALAR_PARTITION_TRACE']='classify'
            env.pop('CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION',None); env.pop('CRUCIBLE_DISABLE_CLOSED_FRAME_PROJECTION',None)
            env.pop('CRUCIBLE_DISABLE_SCALAR_RELATION',None); env.pop('CRUCIBLE_DISABLE_SCALAR_DISJUNCTION',None)
            if disabled: env['CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION']='1'
            result=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=30)
            assert (result.returncode==0)==accepted,(label,disabled,result.stdout)
            if not accepted: assert 'CAT1010' in result.stdout,(label,disabled,result.stdout)
            traces=[line for line in result.stdout.splitlines() if line.startswith('STARTUP_ROOT_PROJECTION regions=')]
            assert traces and all('blocked=0' in line and f'disabled={int(disabled)}' in line for line in traces),(label,disabled,result.stdout)
            assert 'PROOF_SCALAR_RELATION function=classify' in result.stdout and 'symbolic_results=1' in result.stdout,(label,disabled,result.stdout)
    print(label,'PASS',flush=True)
