"""Exact resident test closure evidence changes only for transitive users."""
import json
import pathlib
import sys
import tempfile

sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[4]/"tests"))
from shell_runner import Shell
compiler=pathlib.Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory(prefix="test-evidence-") as directory:
    root=pathlib.Path(directory)
    source=root/"main.cb"
    manifest=root/"cinnabar.yaml"
    manifest.write_text("""version: "2026.12"
defaults:
  profile: checks
profiles:
  checks:
    optimization: O0
    proofs: true
    tests: true
targets:
  app:
    type: executable
    entry: main.cb
""")
    text='''fn shared_value() -> i32 { return 7; }
fn transitive() -> i32 { return shared_value(); }
fn other() -> i32 { return 4; }
#["test"] fn a() -> void { discard transitive(); }
#["test"] fn b() -> void { discard shared_value(); }
#["test"] fn c() -> void { discard other(); }
fn main(i32 argc, char** argv) -> i32 { return 0; }
'''
    source.write_text(text)
    with Shell([str(compiler),"--plain","--no-lsp","--incremental-native",str(manifest)],root,timeout=60) as shell:
        shell.wait_for(lambda data:b"[app] Build succeeded" in data)
        def evidence():
            report=shell.command("test-evidence app").decode(errors="replace")
            data=next(json.loads(line) for line in report.splitlines() if line.startswith("{") and '"tests"' in line)
            assert data["evidenceAvailable"],data
            return {test["name"]:test for test in data["tests"]}
        first=evidence()
        assert set(first)=={"a","b","c"},first
        assert all(test["reusable"] for test in first.values()),first
        assert any("shared_value(" in name for name in first["a"]["dependencies"]),first
        assert any("transitive(" in name for name in first["a"]["dependencies"]),first
        start=len(shell.output())
        source.write_text(text.replace("return 7;","return 8;"))
        shell.wait_for(lambda data:b"[app] Build succeeded" in data,start=start)
        second=evidence()
        for test in first:
            assert first[test]["identity"]==second[test]["identity"],(first,second)
            assert (first[test]["dependencyDigest"]!=second[test]["dependencyDigest"])==(test in {"a","b"}),(first,second)
        print("PASS transitive test dependency digests change only for users; unrelated c retains identity and evidence",flush=True)
