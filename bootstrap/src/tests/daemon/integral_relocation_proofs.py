"""Semantic-only integral relocation: actual new T($source[i]) placement."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve(strict=True)
repo = Path(__file__).resolve().parents[4]
baseline = "--baseline" in sys.argv[2:]
manifest = f"""version: "2026.12"
compiler: {json.dumps(exe.as_posix())}
default_target: app
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:
  debug:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
  clib:
    type: interface
    entry: {json.dumps((repo / "libs/clib/main.cb").as_posix())}
"""

def source(count, *, compact=False, stale=False, small_dest=False, aliased=False, nonunit=False):
    old_init = (f"for (usize i=0; i<{count}; ++i) {{ new usize(void) @ (old+i); }}\n"
                f"clib::memset(old,0,{count} * #sizeof(usize));") if compact else "".join(
                    f"new usize(1) @ (old+{i});\n" for i in range(count))
    destination = ("mut usize* dest=old;" if aliased else
                   f"""mut usize* dest=(mut usize*)clib::malloc({count-1 if small_dest else count} * #sizeof(usize));
    if (dest==nullptr) {{
        for (usize i=0; i<{count}; ++i) {{ discard $old[i]; }}
        clib::free(old); return 0;
    }}""")
    stale_use = "if (stale != 7) { i32* bad=nullptr; discard *bad; }" if stale else ""
    step = "i=i+2" if nonunit else "++i"
    return f"""include <clib>; import <clib>;
fn main(i32 argc,char** argv)->i32 {{
    mut usize* old=(mut usize*)clib::malloc({count} * #sizeof(usize));
    if (old==nullptr) {{ return 0; }}
    {old_init}
    old[0]=7;
    old[{count-1}]=9;
    mut usize& stale=old[0];
    {destination}
    for (usize i=0; i<{count}; {step}) {{ new usize($old[i]) @ (dest+i); }}
    {stale_use}
    if (dest[0] != 7 || dest[{count-1}] != 9) {{ i32* bad=nullptr; discard *bad; }}
    clib::free(old);
    for (usize i=0; i<{count}; ++i) {{ discard $dest[i]; }}
    clib::free(dest);
    return 0;
}}
"""

cases = [
    ("exact_independent_scalar_relocation", source(128), None),
    ("compact_initialized_scalar_relocation", source(128, compact=True), None),
    ("old_source_alias_retired", source(128, stale=True), "invalidated lifetime"),
    ("destination_extent_insufficient", source(2, small_dest=True), "backing"),
    ("source_destination_overlap", source(2, aliased=True), "overlap"),
    ("nonunit_rank_cannot_claim_full_prefix", source(4, nonunit=True), "CAT1010"),
]
with tempfile.TemporaryDirectory(prefix="integral-relocation-") as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for label, text, diagnostic in cases:
        (root / "main.cb").write_text(text, encoding="utf-8")
        run = subprocess.run([exe, "--batch", "check", str(root / "cinnabar.yaml"), "app"], cwd=root,
                             capture_output=True, timeout=60, stdin=subprocess.DEVNULL)
        output = (run.stdout + run.stderr).decode("utf-8", errors="replace")
        print(label, "exit", run.returncode, flush=True)
        if baseline:
            assert run.returncode != 0 and "CAT1010" in output, (label, output)
        elif diagnostic is None:
            assert run.returncode == 0, (label, output)
        else:
            assert run.returncode != 0 and "CAT1010" in output and diagnostic in output, (label, output)
            assert "loop did not converge" not in output, (label, output)
