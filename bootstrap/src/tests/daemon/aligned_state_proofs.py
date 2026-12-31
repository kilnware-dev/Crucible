"""Parameterized native alignment, extent validity, and allocator families."""
import json
import pathlib
import subprocess
import sys
import tempfile

compiler=pathlib.Path(sys.argv[1]).resolve()
provider=pathlib.Path(__file__).resolve().parents[4]/"libs/clib/main.cb"
manifest="""version: "2026.12"
project:
  name: AlignedStateProof
default_target: app
defaults:
  platform: selected
  profile: proof
platforms:
  selected:
    triple: host
    types:
      - std::platform::{platform}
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
    entry: {provider}
"""
bindings="""include <clib>;
import <clib>;
"""
linux=bindings+"""fn main(i32 argc, char** argv) -> i32 {
    mut i64* storage = (mut i64*)clib::aligned_alloc(64, 64);
    if (storage == nullptr) { return 0; }
    new i64(void) @ (storage);
    *storage = 7;
    i64 value = *storage;
    discard $*storage;
    clib::free(storage);
    return (i32)value - 7;
}"""
windows=linux.replace("clib::aligned_alloc(64, 64)","clib::_aligned_malloc(64, 64)").replace("clib::free(storage)","clib::_aligned_free(storage)")
runtime=bindings+"""export fn round_up_allocate(usize bytes, usize alignment) -> mut void* {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) { return nullptr; }
    usize remainder = bytes % alignment;
    if (remainder != 0) {
        usize padding = alignment - remainder;
        if (bytes > ~(usize)0 - padding) { return nullptr; }
        bytes += padding;
    }
    return clib::aligned_alloc(alignment, bytes);
}
fn main(i32 argc, char** argv) -> i32 {
    mut i64* storage = (mut i64*)round_up_allocate(17, 16);
    if (storage == nullptr) { return 0; }
    new i64(7) @ (storage);
    i64 value = *storage;
    discard $*storage;
    clib::free(storage);
    return (i32)value - 7;
}
"""
guarded=bindings+"""fn main(i32 argc, char** argv) -> i32 {
    usize alignment = (usize)argc;
    if (alignment < 8 || (alignment & (alignment - 1)) != 0) { return 0; }
    mut i64* storage = (mut i64*)clib::aligned_alloc(alignment, alignment);
    if (storage == nullptr) { return 0; }
    new i64(7) @ (storage);
    i64 value = *storage;
    discard $*storage;
    clib::free(storage);
    return (i32)value - 7;
}
"""
cases=[
    ("Linux","aligned_scalar_placement",linux,None),
    ("Linux","invalid_alignment",linux.replace("aligned_alloc(64, 64)","aligned_alloc(3, 64)"),"positive power of two"),
    ("Linux","invalid_extent_multiple",linux.replace("aligned_alloc(64, 64)","aligned_alloc(64, 65)"),"exact multiple"),
    ("Linux","insufficient_alignment",linux.replace("aligned_alloc(64, 64)","aligned_alloc(1, 64)"),"placement lacks proved backing alignment"),
    ("Linux","checked_runtime_round_up",runtime,None),
    ("Linux","guarded_runtime_alignment",guarded,None),
    ("Linux","alignment_refined_after_acquisition",guarded.replace("alignment < 8","alignment == 0").replace(
        "    new i64(7)", "    if (alignment < 8) { clib::free(storage); return 0; }\n    new i64(7)"),None),
    ("Linux","runtime_alignment_without_bit_guard",guarded.replace(" || (alignment & (alignment - 1)) != 0",""),"positive power of two"),
    ("Linux","runtime_extent_without_round_up",runtime.replace("    return clib::aligned_alloc(alignment, bytes);","    return clib::aligned_alloc(alignment, bytes + 1);"),"exact multiple"),
    ("Windows","windows_guarded_runtime_alignment",guarded.replace("clib::aligned_alloc(alignment, alignment)","clib::_aligned_malloc(alignment, alignment)").replace("clib::free(storage)","clib::_aligned_free(storage)"),None),
    ("Windows","windows_runtime_alignment_without_bit_guard",guarded.replace("clib::aligned_alloc(alignment, alignment)","clib::_aligned_malloc(alignment, alignment)").replace("clib::free(storage)","clib::_aligned_free(storage)").replace(" || (alignment & (alignment - 1)) != 0",""),"positive power of two"),
    ("Windows","windows_aligned_scalar_placement",windows,None),
    ("Windows","windows_wrong_release",windows.replace("clib::_aligned_free(storage)","clib::free(storage)"),"release requires abstract memory runtime::heap provenance"),
    ("Windows","windows_zero_extent",windows.replace("_aligned_malloc(64, 64)","_aligned_malloc(0, 64)"),"nonzero byte count"),
    ("Windows","windows_bad_alignment",windows.replace("_aligned_malloc(64, 64)","_aligned_malloc(64, 3)"),"positive power of two"),
]
for platform,name,source,diagnostic in cases:
    with tempfile.TemporaryDirectory(prefix="aligned-state-"+name+"-") as temp:
        path=pathlib.Path(temp)
        (path/"main.cb").write_text(source)
        (path/"cinnabar.yaml").write_text(manifest.format(platform=platform,provider=json.dumps(provider.as_posix())))
        native=(platform=="Linux" and sys.platform.startswith("linux")) or (platform=="Windows" and sys.platform=="win32")
        result=subprocess.run([str(compiler),"--batch","build" if native else "check",str(path/"cinnabar.yaml"),"app"],
                              text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        artifacts=list((path/".build").rglob("app.exe" if sys.platform=="win32" else "app"))
        if diagnostic:
            assert result.returncode!=0 and "CAT1010" in result.stdout and diagnostic in result.stdout,(name,result.stdout)
            assert not artifacts,name
        else:
            assert result.returncode==0,(name,result.stdout)
            if native:
                assert len(artifacts)==1,(name,artifacts)
                arguments=["a"]*7 if name in ("guarded_runtime_alignment","alignment_refined_after_acquisition","windows_guarded_runtime_alignment") else []
                assert subprocess.run([str(artifacts[0]),*arguments],timeout=10).returncode==0,name
        print(name,"PASS",flush=True)
