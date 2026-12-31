"""Proof-only native module lease and loader-isolation witnesses.

Uses the actual Win32 declarations; does not load a DLL or execute a fixture.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
repo = Path(__file__).resolve().parents[4]
manifest = """version: "2026.12"
default_target: app
defaults:
  platform: host
  profile: checked
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
"""
bindings = '''include "types.cb";
include "concurrency.cb";
include "shared_library.cb";
import "types.cb";
import "concurrency.cb";
import "shared_library.cb";
#["state": {"operation": "terminate"}]
extern "C" fn abort();
'''
load = '''win32::HMODULE handle = win32::LoadLibraryA("fixture.dll");
    if (handle == nullptr) { return 0; }
'''
close = '''if (win32::FreeLibrary(handle) == win32::BOOL::FALSE) { abort(); }
'''
def entry(body, declarations=""):
    return bindings + declarations + "fn main(i32 argc, char** argv) -> i32 {\n" + body + "\nreturn 0;\n}\n"

cases = {
    "owned_module_lifecycle": (entry(load +
        'discard win32::GetProcAddress(handle, "symbol");\n' + close), None),
    # Two loads can return numerically equal HMODULEs but contribute
    # separate native reference-count leases. Closing A does not consume B.
    "separate_load_leases": (entry(load + '''
        win32::HMODULE other = win32::LoadLibraryA("fixture.dll");
        if (other == nullptr) {
            if (win32::FreeLibrary(handle) == win32::BOOL::FALSE) { abort(); }
            return 0;
        }
    ''' + close + '''
        discard win32::GetProcAddress(other, "symbol");
        if (win32::FreeLibrary(other) == win32::BOOL::FALSE) { abort(); }
    '''), None),
    "failure_retains_lease": (entry(load + '''
        if (win32::FreeLibrary(handle) == win32::BOOL::FALSE) {
            discard win32::GetProcAddress(handle, "symbol");
            if (win32::FreeLibrary(handle) == win32::BOOL::FALSE) { abort(); }
        }
    '''), None),
    "release_then_lookup": (entry(load + close +
        'discard win32::GetProcAddress(handle, "symbol");'), "requires a live owned module lease"),
    "double_release": (entry(load + close + close), "requires a live owned module lease"),
    "failed_release_cannot_be_forgotten": (entry(load +
        'discard win32::FreeLibrary(handle);'), "owned resource"),
    "module_not_generic_handle": (entry(load +
        'discard use_nonmodule(handle);', '''
        extern "intrinsic" fn abstract_require_handle_use(win32::HMODULE handle, bool allow_borrowed);
        extern "C" abstract fn use_nonmodule(win32::HMODULE handle) -> i32 {
            abstract_require_handle_use(handle, false);
            return use_nonmodule(handle);
        }
    '''), "requires a live owned or explicitly borrowed opaque handle"),
    "raw_pointer_not_module": (entry(
        'discard win32::GetProcAddress((win32::HMODULE)(usize)1, "symbol");'), "module lease requires an exact opaque identity"),
    "module_not_memory": (entry(load + 'discard *((char*)handle);\n' + close),
        "native module lease is an ownership token"),
    "query_not_callable": (entry(load + '''
        win32::FARPROC proc = win32::GetProcAddress(handle, "symbol");
        if (proc != nullptr) { discard proc(); }
    ''' + close), "indirect call has no proven state-transition contract"),
    "loader_rejects_lease_cast_as_text": (entry(load + '''
        discard loader_fake_text(handle, (char*)handle);
    ''' + close, '''
        extern "intrinsic" fn abstract_require_module_isolation();
        extern "intrinsic" fn abstract_require_module_lease(win32::HMODULE handle);
        extern "C" abstract fn loader_fake_text(win32::HMODULE handle, char* fake_text) -> i32 {
            abstract_require_module_isolation();
            abstract_require_module_lease(handle);
            return loader_fake_text(handle, fake_text);
        }
    '''), "native module loader requires the exact original checked lease role"),
    "loader_rejects_scalar_pointer_bits": (entry('''
        i32 value = 7;
        discard loader_with_scalar((usize)&value);
    ''', '''
        extern "intrinsic" fn abstract_require_module_isolation();
        extern "C" abstract fn loader_with_scalar(usize bits) -> mut void* {
            abstract_require_module_isolation();
            return loader_with_scalar(bits);
        }
    '''), "native module loader has an unsupported externally reachable argument"),
    "loader_rejects_other_live_native_handle": (entry('''
        mut void* other = acquire_nonmodule();
        if (other == nullptr) { return 0; }
    ''' + load + close, '''
        extern "intrinsic" fn abstract_acquire_handle(mut void* handle);
        extern "C" abstract fn acquire_nonmodule() -> mut void* {
            mut void* handle = acquire_nonmodule();
            if (handle != nullptr) { abstract_acquire_handle(handle); }
            return handle;
        }
    '''), "other native handles"),
    "loader_rejects_borrowed_handle": (entry('''
        win32::HMODULE borrowed = win32::GetModuleHandleW(nullptr);
        if (borrowed == nullptr) { return 0; }
    ''' + load + close), "native module loader cannot preserve escaped, borrowed or global Cinnabar state"),
    "loader_rejects_escaped_storage": (entry('''
        i32 value = 7;
        expose(&value);
    ''' + load + close, '''
        extern "intrinsic" fn abstract_require_output(mut i32* value);
        extern "intrinsic" fn abstract_observe_output(mut i32* value, bool initialized);
        extern "C" abstract fn expose(mut i32* value) {
            abstract_require_output(value);
            expose(value);
            abstract_observe_output(value, true);
        }
    '''), "native module loader cannot preserve escaped, borrowed or global Cinnabar state"),
}

with tempfile.TemporaryDirectory(prefix="win32-module-lease-proof-") as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest, encoding="utf-8")
    for filename in ("types.cb", "concurrency.cb", "shared_library.cb"):
        (root / filename).write_bytes((repo / "libs/windows" / filename).read_bytes())
    for name, (source, expected) in cases.items():
        (root / "main.cb").write_text(source, encoding="utf-8")
        result = subprocess.run(
            [compiler, "--batch", "check", "cinnabar.yaml", "app"],
            cwd=root, text=True, capture_output=True, timeout=60)
        output = result.stdout + result.stderr
        if expected is None:
            assert result.returncode == 0, (name, output)
        else:
            assert result.returncode != 0 and "CAT1010" in output and expected in output, (name, output)
        print(name, "PASS", flush=True)
