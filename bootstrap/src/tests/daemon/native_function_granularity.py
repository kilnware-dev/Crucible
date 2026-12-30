"""A function sharing an old physical bucket no longer recompiles its neighbor."""
import hashlib
import pathlib
import re
import sys
import tempfile
import time

sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[4]/"tests"))
from shell_runner import Shell

compiler=pathlib.Path(sys.argv[1]).resolve()
proofs = len(sys.argv) > 2 and sys.argv[2] == "--proofs"
# Deliberately create a prior physical-bucket collision and retain enough
# distinct functions to exceed the former 128-unit ceiling.
names=[f"leaf_{i}" for i in range(160)]
first={}
collision=None
for name in names:
    bucket=hashlib.sha256(name.encode()).digest()[0]%128
    if bucket in first and collision is None:
        collision=(first[bucket],name)
    first[bucket]=name
assert collision
changed,neighbor=collision
with tempfile.TemporaryDirectory(prefix="native-functions-") as directory:
    root=pathlib.Path(directory)
    source=root/"main.cb"
    manifest=root/"cinnabar.yaml"
    manifest.write_text(f"""version: "2026.12"
defaults:
  profile: proof
profiles:
  proof:
    optimization: O0
    proofs: {str(proofs).lower()}
    debug: false
targets:
  app:
    type: executable
    entry: main.cb
""")
    def payload(value=1):
        defs="".join(f'extern "C" fn {name}() -> i32 {{ return {value if name==changed else 1}; }}\n' for name in names)
        return defs+"fn main(i32 argc, char** argv) -> i32 { return "+" + ".join(f"{name}()" for name in names)+f" - {len(names)}; }}\n"
    source.write_text(payload())
    before=time.monotonic()
    with Shell([str(compiler),"--plain","--no-lsp","--incremental-native",str(manifest)],root,timeout=120) as shell:
        shell.wait_for(lambda data:b"[app] Build succeeded" in data)
        cold=time.monotonic()-before
        def stats():
            report=shell.command("stats app").decode(errors="replace")
            keys=("native_units_total","native_units_compiled","native_units_reused","native_units_materialized",
                  "native_replayed_bodies","semantic_bodies_reused","semantic_bodies_rebuilt")
            return {key:int(re.search(key+r"=(\d+)",report).group(1)) for key in keys}
        initial=stats()
        assert initial["native_units_total"]>=len(names)+1, initial
        assert initial["native_units_compiled"]==initial["native_units_total"], initial
        assert b"Process exited with code 0" in shell.command("run --inline app")
        start=len(shell.output());before=time.monotonic()
        source.write_text(payload(2))
        shell.wait_for(lambda data:b"[app] Build succeeded" in data,start=start)
        warm=time.monotonic()-before
        final=stats()
        assert final["native_units_total"]==initial["native_units_total"],final
        assert final["native_units_compiled"]==final["native_units_materialized"]==1,final
        assert final["native_units_reused"]==final["native_units_total"]-1,final
        if not proofs:
            assert final["native_replayed_bodies"]==final["semantic_bodies_rebuilt"]==1,final
        else:
            assert final["semantic_bodies_rebuilt"]==initial["semantic_bodies_rebuilt"],final
        assert b"Process exited with code 1" in shell.command("run --inline app")
        print(f"PASS proofs={proofs} {changed}/{neighbor} old bucket collision; cold={cold:.3f}s one-function edit={warm:.3f}s {initial=} {final=}",flush=True)
