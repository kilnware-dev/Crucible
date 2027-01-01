"""Run with actual LLVM/LLD-backed Crucible; static and implicit shared libraries."""
import os
import pathlib
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from shell_runner import Shell, run_shell
from process_runner import run_process

exe = pathlib.Path(sys.argv[1]).resolve()
c_frontend = "cl" if os.name == "nt" else "cc"
cpp_frontend = "cl" if os.name == "nt" else "c++"

def write_legacy_manifest(path, contents):
    # This suite establishes native/link ABI behavior, including unmodeled
    # foreign functions. Dedicated CBI-state suites verify proof behavior.
    if "\nprofiles:\n" not in contents:
        profiles = ("\nprofiles:\n  debug:\n    optimization: O0\n    proofs: false"
                    "\n  release:\n    optimization: O2\n    proofs: false\n")
        contents = contents.replace("\ntargets:\n", profiles + "targets:\n", 1)
    else:
        assert "proofs: false" in contents
    path.write_text(contents)

with tempfile.TemporaryDirectory(prefix="crucible-native-lib-") as name:
    root = pathlib.Path(name)
    (root / "math.cb").write_text('module math { include "arithmetic.cb"; import "arithmetic.cb"; }')
    (root / "arithmetic.cb").write_text('export fn add(i32 a, i32 b) -> i32 { return a + b; }')
    (root / "app.cb").write_text('include <math>; import <math>; fn main(i32 argc, char** argv) -> i32 { return add(2, 3); }')
    for kind in ("static", "shared"):
        write_legacy_manifest(root / "cinnabar.yaml", f'version: "12-2026"\ndefault_target: math\ntargets:\n  math:\n    type: {kind}\n    entry: math.cb\n  app:\n    entry: app.cb\n')
        result = run_shell([str(exe)], cwd=root, input="build math\nbuild app\nrun --inline app\nexit\n", capture_output=True, text=True, timeout=30)
        assert result.returncode == 0 and "Process exited with code 5\n" in result.stdout, (result.stdout,result.stderr)
        assert b"math::add(i32;i32)->i32" in (root / ".build/debug/math.cbi").read_bytes()
        print("PASS native "+kind+" library and Cinnabar module import")

with tempfile.TemporaryDirectory(prefix="crucible-native-rich-") as name:
    root = pathlib.Path(name)
    (root / "library.cb").write_text('module data { include "api.cb"; import "api.cb"; }')
    (root / "api.cb").write_text('export class Marker {} export template<typename T> fn identity(T x) -> T { return x; } export fn answer() -> i32 { return 7; }')
    (root / "app.cb").write_text('include <data>; import <data>; fn main(i32 argc, char** argv) -> i32 { i32 x = answer(); return identity(x); }')
    write_legacy_manifest(root / "cinnabar.yaml", 'version: "2026.12"\ndefault_target: app\ntargets:\n  data:\n    type: static\n    entry: library.cb\n  app:\n    entry: app.cb\n')
    commands = "build app\nrun --inline app\nprofile release\nbuild app\nrun --inline app\nexit\n"
    result = run_shell([str(exe)],cwd=root,input=commands,capture_output=True,text=True,timeout=30)
    assert result.returncode == 0 and result.stdout.count("Process exited with code 7\n") == 2, (result.stdout,result.stderr)
    for profile in ("debug","release"):
        assert (root / ".build" / profile / "data.cbi").read_bytes().startswith(b"CINNABAR-CBI-8\n")
    print("PASS native rich CBI and profile isolation")

# Compact CBI cannot encode pointer mutability. A mutable pointer in either
# direction selects a source-backed interface and preserves its semantic type.
with tempfile.TemporaryDirectory(prefix="crucible-pointer-interface-") as name:
    root = pathlib.Path(name)
    (root / "library.cb").write_text(
        'module pointers { export fn forward(mut i32* value) -> mut i32* { return value; } '
        'export fn readonly(i32* value) -> i32* { return value; } }')
    (root / "app.cb").write_text(
        'include <pointers>; import <pointers>; '
        'fn main(i32 argc, char** argv) -> i32 { mut i32 value = 5; '
        'mut i32* pointer = forward(&value); *pointer = 7; return *readonly(pointer); }')
    manifest = root / "cinnabar.yaml"
    write_legacy_manifest(manifest, 'version: "2026.12"\ndefault_target: app\ntargets:\n  pointers:\n    type: static\n    entry: library.cb\n  app:\n    entry: app.cb\n')
    result = run_shell([str(exe)], cwd=root, input="build app\nrun --inline app\nexit\n",
                       capture_output=True, text=True, timeout=30)
    assert result.returncode == 0 and "Process exited with code 7\n" in result.stdout, result
    (root / "app.cb").write_text(
        'include <pointers>; import <pointers>; '
        'fn main(i32 argc, char** argv) -> i32 { i32 value = 5; '
        'mut i32* pointer = readonly(&value); return *pointer; }')
    rejected = run_process([str(exe), "--batch", "check", str(manifest), "app"],
                           cwd=root, capture_output=True, timeout=30)
    assert rejected.returncode == 1 and b"readonly" in rejected.stdout, rejected
    print("PASS CBI preserves mutable and readonly pointer signatures")

# Retained source semantics changed at schema 8. Build actual native bytes,
# then consume only the external CBI/archive (no producer source target).
# Restore the former schema's outer-mut spelling (same byte length) and
# header. It must fail before retained source parsing, even though the
# native archive remains the one for that spelling under the old rule.
with tempfile.TemporaryDirectory(prefix="crucible-component-cbi-") as name:
    import json
    root = pathlib.Path(name)
    producer = root / "producer"
    consumer = root / "consumer"
    producer.mkdir()
    consumer.mkdir()
    (producer / "library.cb").write_text(
        'module pointers { export fn retarget(i32 mut** slot, i32* next) { *slot = next; } }')
    write_legacy_manifest(producer / "cinnabar.yaml",
        'version: "2026.12"\ndefault_target: pointers\ntargets:\n  pointers:\n    type: static\n    entry: library.cb\n')
    built = run_process([str(exe), "--batch", "build", str(producer / "cinnabar.yaml"), "pointers"],
                        cwd=producer, capture_output=True, timeout=30)
    assert built.returncode == 0, built
    libdir = producer / ".build/debug"
    descriptor = libdir / "pointers.cbi"
    current = descriptor.read_bytes()
    assert current.startswith(b"CINNABAR-CBI-8\n") and b"i32 mut**" in current
    assert (libdir / ("pointers.lib" if os.name == "nt" else "pointers.a")).is_file()
    (consumer / "app.cb").write_text(
        'include <pointers>; import <pointers>; fn main(i32 argc, char** argv) -> i32 { '
        'i32 a=1; i32 b=2; i32* p=&a; retarget(&p,&b); return *p; }')
    write_legacy_manifest(consumer / "cinnabar.yaml",
        'version: "2026.12"\ndefault_target: app\ntargets:\n  app:\n    type: executable\n    entry: app.cb\n'
        '    library-paths:\n      - ' + json.dumps(libdir.as_posix()) + '\n')
    args = [str(exe), "--batch", "build", str(consumer / "cinnabar.yaml"), "app"]
    fresh = run_process(args, cwd=consumer, capture_output=True, timeout=30)
    assert fresh.returncode == 0, fresh
    assert (consumer / ".build/debug" / ("app.exe" if os.name == "nt" else "app")).is_file()
    obsolete_descriptor = current.replace(b"i32 mut**", b"mut i32**")
    descriptor.write_bytes(obsolete_descriptor.replace(b"CINNABAR-CBI-8\n", b"CINNABAR-CBI-7\n", 1))
    obsolete = run_process([str(exe), "--batch", "check", str(consumer / "cinnabar.yaml"), "app"],
                           cwd=consumer, capture_output=True, timeout=30)
    assert obsolete.returncode != 0 and b"incompatible Cinnabar interface schema; rebuild the library" in (
        obsolete.stdout + obsolete.stderr), obsolete
    descriptor.write_bytes(current)
    restored = run_process(args, cwd=consumer, capture_output=True, timeout=30)
    assert restored.returncode == 0, restored
    print("PASS external native CBI component qualifiers and rejected obsolete retained source")

with tempfile.TemporaryDirectory(prefix="crucible-native-c-") as name:
    root=pathlib.Path(name)
    (root/"main.cb").write_text('include "native.c"; extern "C" fn answer() -> i32; fn main(i32 argc, char** argv) -> i32 { return answer(); }')
    (root/"native.c").write_text('int answer(void) { return 7; }')
    write_legacy_manifest(root / "cinnabar.yaml", f'version: "2026.12"\nfrontends:\n  .c: {c_frontend}\ntargets:\n  app:\n    entry: main.cb\n')
    result=run_shell([str(exe)],cwd=root,input="build app\nrun --inline app\nexit\n",capture_output=True,text=True,timeout=30)
    assert result.returncode==0 and "Process exited with code 7\n" in result.stdout,(result.stdout,result.stderr)
    print(f"PASS native registered C source compiled by {c_frontend}")

# Compile C and C++ into a Cinnabar static library, consume via CBI and call it.
with tempfile.TemporaryDirectory(prefix="crucible-native-mixed-") as name:
    root=pathlib.Path(name)
    (root/"native").mkdir()
    (root/"native/value.h").write_text('#define VALUE 5\n')
    (root/"native/a.c").write_text('#include "value.h"\nint c_value(void) { return VALUE; }\n')
    (root/"native/b.cpp").write_text('#include <string>\nextern "C" int cpp_value() { return static_cast<int>(std::string("abc").size()); }\n')
    (root/"library.cb").write_text('module mixed { include "api.cb"; import "api.cb"; }')
    (root/"api.cb").write_text('extern "C" fn c_value() -> i32; extern "C" fn cpp_value() -> i32; export fn value() -> i32 { return c_value() + cpp_value(); }')
    (root/"app.cb").write_text('include <mixed>; import <mixed>; fn main(i32 argc, char** argv) -> i32 { return value(); }')
    write_legacy_manifest(root / "cinnabar.yaml", f'version: "2026.12"\nfrontends:\n  .c: {c_frontend}\n  .cpp: {cpp_frontend}\ndefault_target: app\ntargets:\n  mixed:\n    type: static\n    entry: library.cb\n    sources:\n      - native\n    include-paths:\n      - native\n  app:\n    entry: app.cb\n')
    result=run_shell([str(exe)],cwd=root,input="build mixed\nbuild app\nrun --inline app\nexit\n",capture_output=True,text=True,timeout=30)
    assert result.returncode==0 and "Process exited with code 8\n" in result.stdout,(result.stdout,result.stderr)
    print("PASS native C/C++ sources in static Cinnabar library, consumed by CBI")

# The standard library must be consumed through its generated CBI and archive.
if sys.platform.startswith("linux") or os.name == "nt":
    import shutil
    with tempfile.TemporaryDirectory(prefix="crucible-native-std-") as name:
        root = pathlib.Path(name)
        repo = pathlib.Path(__file__).resolve().parents[4]
        shutil.copytree(repo / "libs/std", root / "std")
        shutil.copytree(repo / "libs/clib", root / "clib")
        shutil.copytree(repo / "libs/runtime", root / "runtime")
        platform_library = "windows" if os.name == "nt" else "linux"
        shutil.copytree(repo / "libs" / platform_library, root / platform_library)
        source = (repo / "tests/15_library/containers/bytes.cb").read_text()
        (root / "app.cb").write_text(source)
        write_legacy_manifest(root / "cinnabar.yaml", 'version: "2026.12"\ndefault_target: app\nplatforms:\n  host:\n    triple: host\n    inherit-target-types: true\n  windows:\n    triple: x86_64-pc-windows-msvc\n    types:\n      - std::platform::Windows\n  linux:\n    triple: x86_64-unknown-linux-gnu\n    types:\n      - std::platform::Linux\ntargets:\n  clib:\n    type: interface\n    entry: clib/main.cb\n  std:\n    type: static\n    entry: std/main.cb\n  app:\n    entry: app.cb\n')
        with (root / "cinnabar.yaml").open("a") as manifest:
            manifest.write(f"  {platform_library}:\n    type: static\n    entry: {platform_library}/main.cb\n")
        result = run_shell([str(exe)], cwd=root, input="build std\nbuild app\nrun --inline app\nexit\n", capture_output=True, text=True, timeout=30)
        assert result.returncode == 0 and "Process exited with code 0\n" in result.stdout and "ok" in result.stdout.splitlines(), (result.stdout, result.stderr)
        output = root / ".build/debug"
        assert (output / "std.cbi").is_file()
        assert (output / (platform_library + ".cbi")).is_file()
        assert (output / (platform_library + (".lib" if os.name == "nt" else ".a"))).is_file()
        assert any(p.suffix in (".lib", ".a") for p in output.iterdir())
        print("PASS unified std interface and archive")

# Native link-targets do not complete a class declaration. Import the
# implementation's semantic interface before requiring its layout
# (prov:class-completeness-visibility, prov:build-variant-class-definition).
with tempfile.TemporaryDirectory(prefix="crucible-type-completion-") as name:
    root = pathlib.Path(name)
    (root / "api.cb").write_text('module api { include "decl.cb"; import "decl.cb"; }')
    (root / "decl.cb").write_text('export class Handle;')
    (root / "runtime.cb").write_text('include <api>; module runtime { include "impl.cb"; import "impl.cb"; }')
    (root / "impl.cb").write_text('import <api>; export class Handle { i32 value; }')
    (root / "app.cb").write_text('include <api>; import <api>; fn main(i32 argc, char** argv) -> i32 { return (i32)#sizeof(Handle); }')
    write_legacy_manifest(root / "cinnabar.yaml", 'version: "2026.12"\ndefault_target: app\ntargets:\n  api:\n    type: library-interface\n    entry: api.cb\n  runtime:\n    type: static\n    entry: runtime.cb\n  app:\n    entry: app.cb\n    link-targets:\n      - runtime\n')
    rejected = run_process([str(exe), "--batch", "check", str(root / "cinnabar.yaml"), "app"],
                           cwd=root, capture_output=True, timeout=30)
    assert rejected.returncode == 1 and b"error CAT1006: class definition is not visible" in rejected.stdout, rejected
    output = root / ".build/debug"
    assert not (output / "runtime.cbi").exists(), "static check must not publish the native dependency"
    assert not (output / ("app.exe" if os.name == "nt" else "app")).exists()
    (root / "app.cb").write_text('include <api>; include <runtime>; import <api>; import <runtime>; fn main(i32 argc, char** argv) -> i32 { return (i32)#sizeof(Handle); }')
    result = run_shell([str(exe), "--no-lsp", "--plain"], cwd=root, input="build app\nrun --inline app\nexit\n", capture_output=True, text=True, timeout=30)
    assert result.returncode == 0 and "Process exited with code 4\n" in result.stdout, (result.stdout, result.stderr)
    print("PASS linked runtime layout requires an explicit semantic import")

# A named concept is preserved even in an interface exporting no functions.
with tempfile.TemporaryDirectory(prefix="crucible-named-concept-") as name:
    root = pathlib.Path(name)
    (root / "library.cb").write_text('module constraints { include "api.cb"; import "api.cb"; }')
    (root / "api.cb").write_text('export template<typename T> concept readable { fn T::read(this) -> i32; }')
    (root / "app.cb").write_text('include <constraints>; import <constraints>; class Value { fn read(this) -> i32 { return 7; } } template<typename T> requires readable<T> fn apply(T& value) -> i32 { return value.read(); } fn main(i32 argc, char** argv) -> i32 { Value value; return apply(value); }')
    write_legacy_manifest(root / "cinnabar.yaml", 'version: "2026.12"\ndefault_target: app\ntargets:\n  constraints:\n    type: library-interface\n    entry: library.cb\n  app:\n    entry: app.cb\n')
    result = run_shell([str(exe)], cwd=root, input="build constraints\nbuild app\nrun --inline app\nexit\n", capture_output=True, text=True, timeout=30)
    assert result.returncode == 0 and "Process exited with code 7\n" in result.stdout, (result.stdout, result.stderr)
    assert (root / ".build/debug/constraints.cbi").read_bytes().startswith(b"CINNABAR-CBI-8\n")
    print("PASS exported named concept through CBI")

# Explicit source namespaces and module imports survive rich CBI loading.
with tempfile.TemporaryDirectory(prefix="crucible-module-context-") as name:
    root = pathlib.Path(name)
    (root / "library.cb").write_text(
        'module amalgam { include "widget.cb"; import "widget.cb"; } '
        'export fn unrelated() -> i32 { return 0; }')
    (root / "widget.cb").write_text(
        'namespace amalgam { export using number = i32; fn hidden() -> i32 { return 42; } export fn answer() -> number { return hidden(); } }')
    (root / "app.cb").write_text(
        'include <data>; import <amalgam>; fn main(i32 argc, char** argv) -> i32 { return amalgam::answer(); }')
    write_legacy_manifest(root / "cinnabar.yaml",
        'version: "2026.12"\ndefault_target: app\ntargets:\n  data:\n    type: static\n'
        '    entry: library.cb\n  app:\n    entry: app.cb\n')
    result = run_shell([str(exe)], cwd=root, input="build app\nrun --inline app\nexit\n",
                            capture_output=True, text=True, timeout=30)
    assert result.returncode == 0 and "Process exited with code 42\n" in result.stdout, (result.stdout, result.stderr)
    assert (root / ".build/debug/data.cbi").read_bytes().startswith(b"CINNABAR-CBI-8\n")
    print("PASS explicit namespace through rich CBI")

# One Windows DLL supports both normal CBI linking and explicit address lookup.
if os.name == "nt":
    import json
    with tempfile.TemporaryDirectory(prefix="crucible-native-dll-") as name:
        root = pathlib.Path(name)
        repo = pathlib.Path(__file__).resolve().parents[4]
        (root / "plugin.cb").write_text('module plugin { include "api.cb"; import "api.cb"; }')
        (root / "api.cb").write_text('export extern "C" fn answer() -> i32 { return 42; }')
        (root / "implicit.cb").write_text('include <plugin>; import <plugin>; fn main(i32 argc, char** argv) -> i32 { return answer(); }')
        (root / "explicit.cb").write_text(
            'include <std>; import <std>; '
            'using callback = (extern "C" fn() -> i32)*; '
            'fn main(i32 argc, char** argv) -> i32 { '
            'std::error sample("hello") ?? { default: return 5; }; '
            'std::lib dll("plugin.dll") ?? { default: return 1; }; '
            'std::lib by_name("plugin") ?? { default: return 6; }; '
            'callback from_name = nullptr; '
            'by_name.get_address(@from_name, "answer") ?? { case void: yield; default: return 7; }; '
            'if (from_name() != 42) { return 8; } '
            'callback function = nullptr; '
            'dll.get_address(@function, "answer") ?? { case void: yield; default: return 2; }; '
            'if (function() != 42) { return 3; } '
            'dll.get_address(@function, "missing_symbol") ?? { case void: yield; case std::not_found: return function(); default: return 9; }; '
            'return 4; }')
        manifest = 'version: "2026.12"\ndefault_target: implicit\nplatforms:\n  host:\n    triple: host\n    types:\n      - std::platform::Windows\ntargets:\n'
        for target, kind in (("clib", "interface"), ("windows", "static"), ("std", "static")):
            manifest += f"  {target}:\n    type: {kind}\n    entry: {json.dumps((repo / 'libs' / target / 'main.cb').as_posix())}\n"
        for target, kind in (("plugin", "shared"), ("implicit", "executable"), ("explicit", "executable")):
            manifest += f"  {target}:\n    type: {kind}\n    entry: {target}.cb\n"
        write_legacy_manifest(root / "cinnabar.yaml", manifest)
        result = run_shell([str(exe)], cwd=root, input="build implicit\nbuild explicit\nexit\n",
                                capture_output=True, text=True, timeout=30)
        assert result.returncode == 0 and "Build failed" not in result.stdout, (result.stdout, result.stderr)
        output = root / ".build/debug"
        for artifact in ("plugin.dll", "plugin.lib", "plugin.cbi", "implicit.exe", "explicit.exe", "std.lib", "std.cbi"):
            assert (output / artifact).is_file(), artifact
        for consumer in ("implicit.exe", "explicit.exe"):
            result = run_process([str(output / consumer)], cwd=root, capture_output=True, timeout=30)
            assert result.returncode == 42, (consumer, result.returncode, result.stdout, result.stderr)
        print("PASS Windows DLL exports, implicit linking, explicit typed address lookup and flat publication")

# The executable can obtain its validated native entry from a linked static
# archive. Both a native-only archive and a rich CBI archive must work without
# defining an application-side main.
for rich in (False, True):
    with tempfile.TemporaryDirectory(prefix="crucible-library-main-") as name:
        root = pathlib.Path(name)
        entry = 'extern "C" fn amalgam_entry(i32 argc, char** argv) -> i32; fn main(i32 argc, char** argv) -> i32 { return amalgam_entry(argc, argv); }'
        if rich:
            entry += ' module startup { include "marker.cb"; import "marker.cb"; }'
            (root / "marker.cb").write_text('export class Marker {}')
        (root / "startup.cb").write_text(entry)
        app = 'extern "C" fn amalgam_entry(i32 argc, char** argv) -> i32 { return 36 + argc; }'
        if rich:
            app = 'include <startup>; import <startup>; ' + app
        (root / "app.cb").write_text(app)
        write_legacy_manifest(root / "cinnabar.yaml",
            'version: "2026.12"\ndefault_target: app\ntargets:\n  startup:\n    type: static\n    entry: startup.cb\n'
            '  app:\n    entry: app.cb\n    link-targets:\n      - startup\n')
        result = run_process([str(exe), "--batch", "build", str(root / "cinnabar.yaml"), "app"],
                             cwd=root, capture_output=True, timeout=30)
        assert result.returncode == 0, (result.stdout, result.stderr)
        output = root / ".build/debug"
        archive = output / ("startup.lib" if os.name == "nt" else "startup.a")
        assert archive.is_file()
        executable = output / ("app.exe" if os.name == "nt" else "app")
        launched = run_process([str(executable)], cwd=root, capture_output=True, timeout=30)
        assert launched.returncode == 37, launched

        # A local main must not shadow a linked entry.
        (root / "app.cb").write_text(app + ' fn main(i32 argc, char** argv) -> i32 { return 0; }')
        rejected = run_process([str(exe), "--batch", "check", str(root / "cinnabar.yaml"), "app"],
                               cwd=root, capture_output=True, timeout=30)
        assert rejected.returncode == 1 and (b"multiple definitions of executable entry point" in rejected.stdout or b"multiple definitions of function (ODR violation)" in rejected.stdout), rejected

        # A regular archive and external callback declaration are not proof
        # of an entry. Preserve the existing semantic diagnostic.
        (root / "app.cb").write_text(app)
        (root / "startup.cb").write_text(entry.replace(
            'fn main(i32 argc, char** argv) -> i32', 'extern "C" fn startup_dispatch(i32 argc, char** argv) -> i32'))
        rejected = run_process([str(exe), "--batch", "check", str(root / "cinnabar.yaml"), "app"],
                               cwd=root, capture_output=True, timeout=30)
        assert rejected.returncode == 1 and b"error CAT1006: executable target must define main" in rejected.stdout, rejected

        # A Cinnabar-defined static entry obeys the same signature contract
        # as an application-defined one, before native linking.
        (root / "startup.cb").write_text(entry.replace(
            'fn main(i32 argc, char** argv) -> i32 { return amalgam_entry(argc, argv); }',
            'fn main() -> i32 { return 0; }'))
        rejected = run_process([str(exe), "--batch", "check", str(root / "cinnabar.yaml"), "app"],
                               cwd=root, capture_output=True, timeout=30)
        assert rejected.returncode != 0 and b"executable entry point must be fn main(i32, char**) -> i32" in rejected.stdout, rejected
        print("PASS static archive supplies validated executable entry", rich)


# Same-target static checks link a private transient image from the existing
# native archive. They must not pull the framework entry member (which calls a
# callback provided only by the actual application), or run dependencies' tests.
with tempfile.TemporaryDirectory(prefix="crucible-static-check-") as name:
    root = pathlib.Path(name)
    manifest = root / "cinnabar.yaml"
    configuration = (
        'version: "2026.12"\ndefault_target: startup\ndefaults:\n  profile: debug\n'
        'profiles:\n  debug:\n    optimization: O0\n    proofs: false\n    tests: true\n'
        '  release:\n    optimization: O2\n    proofs: false\n    tests: false\n'
        '  optimized_checks:\n    optimization: O2\n    proofs: false\n    tests: true\n'
        'targets:\n  dependency:\n    type: static\n    entry: dependency.cb\n'
        '  startup:\n    type: static\n    entry: startup.cb\n'
        '  app:\n    entry: app.cb\n    link-targets:\n      - startup\n')
    write_legacy_manifest(manifest, configuration)
    (root / "dependency.cb").write_text(
        'module dependency { export fn answer() -> i32 { return 7; } }\n'
        'class DependencyFailure {}\n'
        '#["test"] fn dependency_failure() -> void ! DependencyFailure { raise DependencyFailure(); }\n')
    (root / "shared.cb").write_text('import <dependency>; export fn shared_value() -> i32 { return answer(); }')
    (root / "startup.cb").write_text(
        'include <dependency>; import <dependency>; include "shared.cb"; import "shared.cb";\n'
        'extern "C" fn app_entry(i32 argc, char** argv) -> i32;\n'
        'fn private_leaf(i32 argc, char** argv) -> i32 { return app_entry(argc, argv) + shared_value() - 7; }\n'
        'fn private_middle(i32 argc, char** argv) -> i32 { return private_leaf(argc, argv); }\n'
        'fn main(i32 argc, char** argv) -> i32 { return private_middle(argc, argv); }\n'
        'meta if (concept { typename std::build::Tests; }) { include "checks.cb"; }\n')
    checks = root / "checks.cb"
    good_checks = (
        'import "shared.cb"; class CheckFailure {}\n'
        'export extern "C" fn test_only_mock() -> i32 { return shared_value(); }\n'
        '#["test"] fn passes() -> void ! CheckFailure { if (test_only_mock() != 7) { raise CheckFailure(); } }\n'
        '#["test"] fn after_failure() -> void {}\n')
    checks.write_text(good_checks)
    (root / "app.cb").write_text(
        'extern "C" fn app_entry(i32 argc, char** argv) -> i32 { return 36 + argc; }\n'
        '#["test"] fn app_check() -> void {}\n')

    def batch(operation, target):
        return run_process([str(exe), "--batch", operation, str(manifest), target],
                           cwd=root, capture_output=True, timeout=30)

    checked = batch("test", "startup")
    assert checked.returncode == 0 and b"PASS passes" in checked.stdout and b"PASS after_failure" in checked.stdout, checked
    assert b"dependency_failure" not in checked.stdout, checked
    output = root / ".build/debug"
    archive = output / ("startup.lib" if os.name == "nt" else "startup.a")
    assert archive.is_file()
    assert b"__crucible_archive_tests_v1_startup" in archive.read_bytes()
    assert not list(output.glob("*.dll")) and not list(output.glob("*.so")) and not list(output.glob("*.exe"))

    # Repeated interactive checks use the same compiled archive: only the
    # tiny transient linked image changes, with no second source build.
    import re
    with Shell([str(exe)], root, 30) as shell:
        checked = shell.command("test startup")
        before = shell.command("stats startup")
        run = shell.command("test startup")
        after = shell.command("stats startup")
        assert b"PASS passes" in checked and b"PASS passes" in run, (checked, run)
        assert re.search(rb"artifact_requests=(\d+)", before).group(1) == re.search(
            rb"artifact_requests=(\d+)", after).group(1), (before, after)
        assert shell.finish().returncode == 0

    # Application normal execution still calls the framework-owned native main;
    # its test mode selects only its directly compiled checks.
    built = batch("build", "app")
    assert built.returncode == 0, built
    app = output / ("app.exe" if os.name == "nt" else "app")
    launched = run_process([str(app)], cwd=root, capture_output=True, timeout=30)
    assert launched.returncode == 37 and b"PASS" not in launched.stdout, launched
    launched = run_process([str(app)], cwd=root, capture_output=True, timeout=30,
                           env={**os.environ, "CRUCIBLE_CHECK": "1"})
    assert launched.returncode == 0 and b"PASS app_check" in launched.stdout and b"PASS passes" not in launched.stdout, launched

    # Tests continue after a typed failure; a failed check isn't a build failure.
    checks.write_text(good_checks.replace('#["test"] fn after_failure()',
        '#["test"] fn fails() -> void ! CheckFailure { raise CheckFailure(); }\n#["test"] fn after_failure()'))
    failed = batch("test", "startup")
    assert failed.returncode == 1 and b"PASS passes" in failed.stdout and b"FAIL fails" in failed.stdout and b"PASS after_failure" in failed.stdout, failed
    assert b"dependency_failure" not in failed.stdout, failed

    write_legacy_manifest(manifest, configuration.replace("profile: debug", "profile: optimized_checks"))
    optimized = batch("test", "startup")
    assert optimized.returncode == 1 and b"FAIL fails" in optimized.stdout and b"PASS after_failure" in optimized.stdout, optimized

    # Release excludes the entire test module, including helpers and its
    # native dispatcher, even when the file is absent.
    checks.unlink()
    write_legacy_manifest(manifest, configuration.replace("profile: debug", "profile: release"))
    built = batch("build", "startup")
    assert built.returncode == 0, built
    release = root / ".build/release" / archive.name
    assert b"__crucible_archive_tests_v1_startup" not in release.read_bytes()
    assert b"test_only_mock" not in release.read_bytes()
    print("PASS static same-target typed checks, linked application modes, and release exclusion")


# A raised failure escaping global initialization terminates before main.
for mode in ("success", "constructor", "rethrow"):
    with tempfile.TemporaryDirectory(prefix="crucible-global-failure-") as name:
        root = pathlib.Path(name)
        declaration = 'Item value(false);'
        if mode == "constructor":
            declaration = 'Item value(true);'
        elif mode == "rethrow":
            declaration = 'i32 value = answer() ?? { case Failure problem: raise $problem; };'
        (root / "app.cb").write_text(
            'extern "C" fn puts(char* text) -> discard i32; '
            'extern "C" fn fflush(mut void* stream) -> discard i32; '
            'class Failure {} class Item { i32 number; fn Item(bool fail) ! Failure : this.number = 42 { '
            'if (fail) { raise Failure(); } } } '
            'fn answer() -> i32 ! Failure { raise Failure(); } '
            + declaration + ' fn main(i32 argc, char** argv) -> i32 { puts("main entered"); fflush(nullptr); return 0; }')
        write_legacy_manifest(root / "cinnabar.yaml", 'version: "2026.12"\ndefault_target: app\ntargets:\n  app:\n    entry: app.cb\n')
        result = run_shell([str(exe)], cwd=root, input="build app\nexit\n", capture_output=True, text=True, timeout=30)
        assert result.returncode == 0 and "Build failed" not in result.stdout, (result.stdout, result.stderr)
        artifact = root / ".build/debug" / ("app.exe" if os.name == "nt" else "app")
        assert artifact.is_file(), artifact
        result = run_process([str(artifact)], cwd=root, capture_output=True, timeout=30)
        if mode == "success":
            assert result.returncode == 0 and result.stdout.replace(b"\r\n", b"\n") == b"main entered\n", result
        else:
            abnormal = (result.returncode & 0xC0000000) == 0xC0000000 if os.name == "nt" else result.returncode < 0
            assert abnormal and result.stdout == b"", (mode, result.returncode, result.stdout, result.stderr)
        print("PASS global initialization", mode)

# An attributed ordinary function must not be reduced to the metadata-free
# compact interface. The source-backed import participates in entity metadata.
with tempfile.TemporaryDirectory(prefix="crucible-attributed-cbi-") as name:
    root = pathlib.Path(name)
    (root / "library.cb").write_text('module metadata { include "api.cb"; import "api.cb"; }')
    (root / "api.cb").write_text('#["producer-key"] export fn answer() -> i32 { return 7; }')
    (root / "app.cb").write_text('include <metadata>; import <metadata>; fn main(i32 argc, char** argv) -> i32 { return answer(); }')
    write_legacy_manifest(root / "cinnabar.yaml", 'version: "2026.12"\ndefault_target: app\ntargets:\n  metadata:\n    type: static\n    entry: library.cb\n  app:\n    entry: app.cb\n')
    result = run_shell([str(exe)], cwd=root, input="build app\nrun --inline app\nexit\n", capture_output=True, text=True, timeout=30)
    assert result.returncode == 0 and "Process exited with code 7\n" in result.stdout, (result.stdout, result.stderr)
    assert b'producer-key' in (root / ".build/debug/metadata.cbi").read_bytes()
    (root / "app.cb").write_text('include <metadata>; import <metadata>; #["producer-key": 8] fn answer() -> i32; fn main(i32 argc, char** argv) -> i32 { return answer(); }')
    result = run_shell([str(exe)], cwd=root, input="build app\nexit\n", capture_output=True, text=True, timeout=30, allow_failure=True)
    assert "duplicate attribute key on the same semantic entity" in result.stdout + result.stderr, (result.stdout, result.stderr)
    print("PASS attributed ordinary function through source-backed CBI")
