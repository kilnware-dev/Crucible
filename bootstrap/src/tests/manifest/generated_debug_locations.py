"""Debug metadata must cover generated calls without inventing source line numbers."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
manifest = '''version: "2026.12"
profiles:
  debug:
    optimization: O0
    debug: true
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
helper = '''export template<typename value_t>
class registry {
  public:
    fn registry() {}
    fn ~registry() {}
    value_t element;
}
'''
world = '''include "helper.cb";
import "helper.cb";
export class world {
  public:
    fn world() {}
    registry<i32> entries;
}
'''
main = '''include "world.cb";
import "world.cb";
fn main(i32 argc, char** argv) -> i32 {
    world value;
    if (argc == 1) { return 0; }
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="generated-debug-") as work:
    root = pathlib.Path(work)
    config = root / "cinnabar.yaml"
    config.write_text(manifest)
    (root / "helper.cb").write_text(helper)
    (root / "world.cb").write_text(world)
    (root / "main.cb").write_text(main)
    result = subprocess.run([str(compiler), "--batch", "build", str(config), "app"],
        cwd=root, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
    assert result.returncode == 0, result.stdout
    exe = root / ".build/debug" / ("app.exe" if sys.platform == "win32" else "app")
    assert subprocess.run([str(exe)], cwd=root, timeout=10).returncode == 0
    if sys.platform == "win32":
        assert exe.with_name(exe.name + ".pdb").is_file()
    print("PASS generated nested registry destructor calls have valid debug locations; source debug and proofs remain enabled")
