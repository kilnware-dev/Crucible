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

    # A provider-private native ABI callback is different from a public
    # native binding. Taking its address in an entirely disconnected source
    # provider implementation does not publish an executable callback.
    callback_provider = '''include "api.cb";
module provider { import "api.cb"; }
'''
    callback_api = '''using Callback = (extern "system" fn() -> i32)*;
extern "system" fn detached_callback() -> i32 {
    i32* pointer = nullptr;
    return *pointer;
}
export fn safe() -> i32 { return 7; }
export fn make_callback() -> Callback { return &detached_callback; }
'''
    case = root / "detached-private-abi"
    create(case, header + main, callback_provider)
    (case / "providers/provider/api.cb").write_text(callback_api)
    result = run(case, "--batch", "build", "cinnabar.yaml", "app")
    assert result.returncode == 0, result.stdout + result.stderr
    executable = case / ".build/debug" / ("app.exe" if sys.platform=="win32" else "app")
    assert b"detached_callback" not in executable.read_bytes()
    print("PASS private ABI callback only addressed inside omitted provider body has no native definition", flush=True)

    (case / "main.cb").write_text(header + main.replace("return safe() - 7;",
        "discard make_callback(); return safe() - 7;"))
    result = run(case, "--batch", "build", "cinnabar.yaml", "app")
    assert result.returncode != 0 and "CAT1010" in result.stdout + result.stderr and "null" in result.stdout + result.stderr, result.stdout + result.stderr
    print("PASS retaining address creation retains independent private ABI callback proof", flush=True)

    # Direct module membership is public source visibility even without an
    # explicit export attribute, and must not silently privatize a native ABI.
    rejected("public_module_abi", header + main, '''module provider {
    fn safe() -> i32 { return 7; }
    extern "system" fn published_callback() -> i32 { i32* p = nullptr; return *p; }
}
''')
    rejected("nonprovider_abi", header + main + '''
extern "system" fn own_callback() -> i32 { i32* p = nullptr; return *p; }
''')

    # A real retained private ABI definition must use INTERNAL native
    # linkage, not an external symbol hidden only by a language import rule.
    case = root / "private-abi-linkage"
    create(case, header + "fn main(i32 argc, char** argv) -> i32 { return call_private() - 7; }",
           callback_provider, kind="llvm-ir")
    (case / "providers/provider/api.cb").write_text('''extern "system" fn retained_callback() -> i32 { return 7; }
export fn call_private() -> i32 { return retained_callback(); }
''')
    (case / "cinnabar.yaml").write_text((case / "cinnabar.yaml").read_text().replace("tests: true", "tests: false"))
    result = run(case, "--batch", "build", "cinnabar.yaml", "app")
    assert result.returncode == 0, result.stdout + result.stderr
    ir = (case / ".build/debug/app.ll").read_text()
    assert any(line.startswith("define internal ") and "$crucible.provider.abi." in line and "retained_callback" in line
               for line in ir.splitlines()), ir
    print("PASS retained private ABI implementation has actual LLVM internal linkage", flush=True)

    # The same retained definition must not leak into a native shared
    # library's explicit export list or Cinnabar interface.
    (case / "main.cb").write_text(header + 'export extern "C" fn public_bridge() -> i32 { return call_private(); }')
    (case / "cinnabar.yaml").write_text((case / "cinnabar.yaml").read_text().replace("type: llvm-ir", "type: shared"))
    result = run(case, "--batch", "build", "cinnabar.yaml", "app")
    assert result.returncode == 0, result.stdout + result.stderr
    descriptor = (case / ".build/debug/app.cbi").read_bytes()
    assert b"$crucible.provider.abi." not in descriptor and b"retained_callback" not in descriptor, descriptor
    import ctypes
    extension = ".dll" if sys.platform=="win32" else ".dylib" if sys.platform=="darwin" else ".so"
    library = ctypes.CDLL(str(case / ".build/debug" / ("app" + extension)))
    assert library.public_bridge() == 7
    try:
        getattr(library, "retained_callback")
    except AttributeError:
        pass
    else:
        raise AssertionError("private ABI callback leaked into shared native exports")
    print("PASS public shared ABI still callable and private callback not published", flush=True)

    # A CBI cannot forge the reserved compiler-owned private ABI identity.
    producer = root / "forged-cbi-producer"
    producer.mkdir()
    (producer / "api.cb").write_text("export class Marker {} export fn answer() -> i32 { return 7; }")
    (producer / "main.cb").write_text('module fixture { include "api.cb"; import "api.cb"; }')
    (producer / "cinnabar.yaml").write_text('version: "2026.12"\ntargets:\n  fixture:\n    type: static\n    entry: main.cb\n')
    result = run(producer, "--batch", "build", "cinnabar.yaml", "fixture")
    assert result.returncode == 0, result.stdout + result.stderr
    products = producer / ".build/debug"
    descriptor_path = products / "fixture.cbi"
    data = descriptor_path.read_bytes()
    symbol = b'"fixture::answer()->i32"'
    assert symbol in data, data
    descriptor_path.write_bytes(data.replace(symbol, b'"$crucible.provider.abi.answer()->i32#0"'))
    consumer = root / "forged-cbi-consumer"
    consumer.mkdir()
    (consumer / "main.cb").write_text('include <fixture>; import <fixture>; fn main(i32 argc, char** argv) -> i32 { return answer() - 7; }')
    (consumer / "cinnabar.yaml").write_text('version: "2026.12"\ntargets:\n  app:\n    entry: main.cb\n    library-paths:\n      - ' + json.dumps(products.as_posix()) + '\n')
    result = run(consumer, "--batch", "check", "cinnabar.yaml", "app")
    assert result.returncode != 0 and "invalid source symbol" in result.stdout + result.stderr, result.stdout + result.stderr
    print("PASS imported CBI cannot designate compiler-private ABI symbol namespace", flush=True)
