"""Producer-verified direct native-wait CBI forwarding, same-process proof.

Builds one tiny standalone archive and one executable (never runs the
executable). Uses actual Win32 kernel entry names, not synthetic unresolved
symbols or a competing explicit native archive.
"""
from pathlib import Path
import json
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
manifest = """version: "2026.12"
default_target: app
defaults:
  profile: checked
  platform: host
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
  bridge:
    type: static
    entry: bridge.cb
  app:
    type: executable
    entry: main.cb
"""
api = r'''extern "intrinsic" {
    fn abstract_require_handle_use(mut void* handle, bool allow_borrowed);
    fn abstract_wait_handle(mut void* handle);
}
export extern "system" abstract fn WaitForSingleObject(mut void* handle, u32 milliseconds) -> u32 {
    abstract_require_handle_use(handle, true);
    u32 result = WaitForSingleObject(handle, milliseconds);
    if (result != 0) { return result; }
    abstract_wait_handle(handle);
    return result;
}
export fn forward_wait(mut void* handle, u32 milliseconds) -> u32 {
    return WaitForSingleObject(handle, milliseconds);
}
export fn forward_literal(mut void* handle) -> u32 {
    return WaitForSingleObject(handle, 0);
}
'''
consumer = r'''include <bridge>;
import <bridge>;
extern "intrinsic" {
    fn abstract_acquire_handle(mut void* handle);
    fn abstract_release_handle(mut void* handle);
    fn abstract_require_handle_use(mut void* handle, bool allow_borrowed);
}
#[ "state": { "operation": "terminate" } ]
extern "C" fn abort();
extern "system" abstract fn CreateEventW(mut void* security, i32 manual_reset, i32 initial_state, wchar* name) -> mut void* {
    if (security != nullptr || manual_reset != 1 || initial_state != 1 || name != nullptr) {
        raise "only unnamed signaled manual-reset events are modeled here";
    }
    mut void* handle = CreateEventW(security, manual_reset, initial_state, name);
    if (handle == nullptr) { return handle; }
    abstract_acquire_handle(handle);
    return handle;
}
extern "system" abstract fn CloseHandle(mut void* handle) -> i32 {
    abstract_require_handle_use(handle, false);
    i32 status = CloseHandle(handle);
    if (status == 0) { return status; }
    abstract_release_handle(handle);
    return status;
}
'''
valid = consumer + r'''
fn outer_wait(mut void* input) -> u32 { return forward_literal(input); }
fn main(i32 argc, char** argv) -> i32 {
    mut void* handle = CreateEventW(nullptr, 1, 1, nullptr);
    if (handle == nullptr) { return 0; }
    if (forward_wait(handle, 0) != 0) { abort(); }
    if (outer_wait(handle) != 0) { abort(); }
    if (CloseHandle(handle) == 0) { abort(); }
    return 0;
}
'''
invalid = consumer + r'''
fn main(i32 argc, char** argv) -> i32 {
    i32 value = 7;
    discard forward_wait((mut void*)&value, 0);
    return 0;
}
'''
multi = api + r'''
export fn two_native_waits(mut void* handle) -> u32 {
    discard WaitForSingleObject(handle, 0);
    return WaitForSingleObject(handle, 0);
}
'''
unsupported = consumer + r'''
fn main(i32 argc, char** argv) -> i32 {
    mut void* handle = CreateEventW(nullptr, 1, 1, nullptr);
    if (handle == nullptr) { return 0; }
    discard two_native_waits(handle);
    if (CloseHandle(handle) == 0) { abort(); }
    return 0;
}
'''

def write(root, source, bridge_api=api, settings=manifest):
    (root/"cinnabar.yaml").write_text(settings, encoding="utf-8")
    (root/"main.cb").write_text(source, encoding="utf-8")
    if bridge_api is not None:
        (root/"bridge.cb").write_text('module bridge { include "api.cb"; import "api.cb"; }', encoding="utf-8")
        (root/"api.cb").write_text(bridge_api, encoding="utf-8")

def run(root, command, target):
    return subprocess.run([compiler, "--batch", command, "cinnabar.yaml", target],
                          cwd=root, text=True, capture_output=True, timeout=90)

def output(result):
    return result.stdout + result.stderr

with tempfile.TemporaryDirectory(prefix="cbi-native-wait-") as directory:
    root = Path(directory)
    positive = root/"positive"; positive.mkdir(); write(positive, valid)
    built = run(positive, "build", "app")
    assert built.returncode == 0, output(built)
    assert (positive/".build/checked/bridge.cbi").exists()
    print("producer-bound concrete capability replay through direct and local forwarding PASS", flush=True)

    negative = root/"negative"; negative.mkdir(); write(negative, invalid)
    checked = run(negative, "build", "app")
    assert checked.returncode != 0 and "CAT1010" in output(checked) and "live owned or explicitly borrowed opaque handle identity" in output(checked), output(checked)
    print("concrete invalid input rejected by actual native contract PASS", flush=True)

    duplicate = root/"multi"; duplicate.mkdir(); write(duplicate, unsupported, multi)
    checked = run(duplicate, "build", "app")
    assert checked.returncode != 0 and "CAT1010" in output(checked) and "foreign call has no trusted state-transition contract" in output(checked), output(checked)
    print("multi-operation wrapper not published as one forwarding operation PASS", flush=True)

    prebuilt = root/"prebuilt"; prebuilt.mkdir()
    external_path = json.dumps((positive/".build/checked").as_posix())
    settings = manifest.replace('  bridge:\n    type: static\n    entry: bridge.cb\n', '').replace(
        "    entry: main.cb", "    entry: main.cb\n    library-paths:\n      - " + external_path)
    write(prebuilt, valid, None, settings)
    checked = run(prebuilt, "check", "app")
    assert checked.returncode != 0 and "CAT1010" in output(checked), output(checked)
    print("prebuilt without live producer evidence rejected PASS", flush=True)
