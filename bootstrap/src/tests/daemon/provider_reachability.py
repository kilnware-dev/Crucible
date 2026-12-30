"""Private source-provider bodies absent from the complete native root closure."""
import json
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()

manifest = '''version: "2026.12"
profiles:
  debug:
    optimization: O0
    tests: true
providers:
  - type: directory
    path: providers
targets:
  app:
    type: executable
    entry: main.cb
'''
provider = '''module provider {
    fn safe() -> i32 { return 7; }
    fn dangerous() -> i32 {
        i32* pointer = nullptr;
        return *pointer;
    }
    fn through_other_provider_body() -> i32 { return dangerous(); }
}
'''
header = "include <provider>; import <provider>;\n"
main = "fn main(i32 argc, char** argv) -> i32 { return safe() - 7; }"


def run(root, *args, input=None):
    return subprocess.run([str(compiler), *args], cwd=root, input=input,
                          capture_output=True, text=True, timeout=90)


def create(root, source, provider_source=provider, kind="executable"):
    (root / "providers/provider").mkdir(parents=True)
    (root / "providers/provider/main.cb").write_text(provider_source)
    (root / "main.cb").write_text(source)
    (root / "cinnabar.yaml").write_text(manifest.replace("type: executable", "type: " + kind))


with tempfile.TemporaryDirectory(prefix="crucible-provider-reachability-") as directory:
    root = pathlib.Path(directory)
    case = root / "unreachable"
    create(case, header + main)
    result = run(case, "--batch", "build", "cinnabar.yaml", "app")
    assert result.returncode == 0, result.stdout + result.stderr
    executable = case / ".build/debug" / ("app.exe" if sys.platform=="win32" else "app")
    assert subprocess.run([str(executable)], cwd=case, timeout=10).returncode == 0
    result = run(case, "--plain", "--no-lsp", "cinnabar.yaml", input="build app\nproofs app\nexit\n")
    reports = []
    for line in result.stdout.splitlines():
        if "{" not in line: continue
        try:
            candidate = json.loads(line[line.index("{"):])
            if "functions" in candidate: reports.append(candidate)
        except (ValueError, KeyError):
            pass
    assert reports, result.stdout + result.stderr
    functions = {item["function"]: item for item in reports[-1]["functions"]}
    assert functions["dangerous"]["status"] == "deferred_unreachable_provider", functions
    assert functions["through_other_provider_body"]["status"] == "deferred_unreachable_provider", functions
    assert functions["safe"]["status"] != "deferred_unreachable_provider", functions
    assert b"dangerous" not in executable.read_bytes(), "unreachable native provider symbol was emitted"
    print("PASS unreachable private provider bodies reported deferred and omitted from native executable", flush=True)

    # Exercise both native library publication paths as well. The real
    # foreign export must survive; disconnected provider definitions must not
    # appear in either native product or the producer-owned CBI source.
    for kind in ("static", "shared"):
        case = root / ("safe-" + kind)
        create(case, header + 'export extern "C" fn public_export() -> i32 { return safe(); }',
               kind=kind)
        result = run(case, "--batch", "build", "cinnabar.yaml", "app")
        assert result.returncode == 0, result.stdout + result.stderr
        extension = (".lib" if sys.platform=="win32" else ".a") if kind=="static" else (
            ".dll" if sys.platform=="win32" else ".dylib" if sys.platform=="darwin" else ".so")
        product = case / ".build/debug" / ("app" + extension)
        descriptor = case / ".build/debug/app.cbi"
        assert product.exists() and descriptor.exists(), result.stdout
        assert b"dangerous" not in product.read_bytes()
        assert b"dangerous" not in descriptor.read_bytes()
        print("PASS", kind, "native boundary retains reachable code and omits detached provider bodies", flush=True)

    def rejected(name, source, provider_source=provider, kind="executable"):
        case = root / name
        create(case, source, provider_source, kind)
        result = run(case, "--batch", "build", "cinnabar.yaml", "app")
        diagnostic = result.stdout + result.stderr
        assert result.returncode != 0 and "CAT1010" in diagnostic and "null" in diagnostic, diagnostic
        print("PASS", name, "retains unsafe provider/root proof obligation", flush=True)

    rejected("direct_call", header + main.replace("safe() - 7", "dangerous()"))
    rejected("transitive_call", header + main.replace("safe() - 7", "through_other_provider_body()"))
    rejected("address_taken", header + '''using Callback = (fn() -> i32)*;
fn get_callback() -> Callback { return &dangerous; }
''' + main)
    rejected("indirect_call", header + '''using Callback = (fn() -> i32)*;
fn main(i32 argc, char** argv) -> i32 { Callback callback = &dangerous; return callback(); }
''')
    rejected("infeasible_branch_reference", header + main.replace(
        "return safe() - 7;", "if (false) { return dangerous(); } return safe() - 7;"))
    rejected("foreign_entry", header + main, provider + '''
export extern "C" fn native_boundary() -> i32 { i32* p = nullptr; return *p; }
''')
    rejected("user_export", header + main + '''
export fn public_boundary() -> i32 { i32* p = nullptr; return *p; }
''')
    rejected("static_export", header + '''
export fn public_boundary() -> i32 { return dangerous(); }
''', kind="static")
    rejected("shared_export", header + '''
export fn public_boundary() -> i32 { return dangerous(); }
''', kind="shared")
    rejected("startup", header + "mut i32 state = dangerous();\n" + main)
    rejected("test_root", header + main + '''
#[ "test" ] fn runtime_case() { discard dangerous(); }
''')
    rejected("harness_setup", header + main + '''
#[ "test" ] class Fixture {
    i32 value;
    fn Fixture() : this.value = dangerous() {}
    fn ~Fixture() {}
    #[ "test" ] fn runtime_case(this) {}
}
''')
