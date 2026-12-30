"""Tagged unions retain their own active member lifetime in records and globals."""
import json
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
providers = pathlib.Path(__file__).resolve().parents[4] / "libs"
manifest = '''version: "2026.12"
defaults:
  platform: host
  profile: proof
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
  linux:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux
profiles:
  proof:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - ''' + json.dumps(providers.as_posix()) + '\n'

optional = '''include <std>;
import <std>;
mut std::optional<i32> slot;
fn main(i32 argc, char** argv) -> i32 {
    i32 fallback = 17;
    i32& absent = slot.value_or(fallback);
    if (slot.has_value() || absent != 17) { return 1; }
    @slot.set(7);
    i32& observed = slot.value_or(fallback);
    if (!slot.has_value() || observed != 7) { return 2; }
    @slot.value() ?? {
        case mut i32& payload: { payload = 9; yield; }
        case std::no_value: return 3;
    };
    if (observed != 9) { return 4; }
    @slot.reset();
    if (slot.has_value()) { return 5; }
    return 0;
}
'''

nested = '''using choice = i32 | bool;
class nested {
    choice value;
    fn nested() : this.value = 7 {}
};
class object {
    nested item;
    fn object() {}
};
fn main(i32 argc, char** argv) -> i32 {
    object box;
    object other;
    i32* alias;
    box.item.value ?? {
        case i32 number: { alias = &number; yield; }
        case bool: return 1;
    };
    other.item.value = false;
    return *alias - 7;
}
'''

standalone = '''using choice = i32 | bool;
mut choice slot = 7;
fn main(i32 argc, char** argv) -> i32 {
    slot ?? {
        case i32 number: { if (number != 7) { return 1; } yield; }
        case bool: return 2;
    };
    slot = false;
    slot ?? {
        case i32: return 3;
        case bool value: { if (value) { return 4; } yield; }
    };
    return 0;
}
'''

scope = '''include <std>;
import <std>;
fn main(i32 argc, char** argv) -> i32 {
    i32* alias;
    {
        std::optional<i32> slot(7);
        i32 fallback = 17;
        i32& observed = slot.value_or(fallback);
        alias = &observed;
    }
    return *alias - 7;
}
'''

uninitialized = '''include <std>;
import <std>;
const bool earlier = slot.has_value();
mut std::optional<i32> slot;
fn main(i32 argc, char** argv) -> i32 { if (earlier) { return 1; } return 0; }
'''

class_optional = '''include <std>;
import <std>;
class payload {
    i32 value;
    fn payload(i32 number) : this.value = number {}
    fn payload(payload& other) : this.value = other.value {}
};
fn main(i32 argc, char** argv) -> i32 {
    payload fallback(1);
    payload initial(7);
    std::optional<payload> slot($initial);
    payload& borrowed = slot.value_or(fallback);
    if (borrowed.value != 7) { return 1; }
    @slot.reset();
    payload replacement(9);
    @slot.set($replacement);
    payload& fresh = slot.value_or(fallback);
    if (fresh.value != 9) { return 2; }
    return 0;
}
'''

cases = [
    ("global_optional", optional, None),
    ("nested_union_distinct_object", nested, None),
    ("standalone_global_union", standalone, None),
    ("inactive_payload", nested.replace("other.item.value = false;", "box.item.value = false;"), "invalidated lifetime"),
    ("reset_payload_alias", optional.replace("if (slot.has_value()) { return 5; }", "if (observed != 9) { return 5; }"), "invalidated lifetime"),
    ("reengaged_payload_alias", optional.replace("if (slot.has_value()) { return 5; }", "@slot.set(9); if (observed != 9) { return 5; }"), "invalidated lifetime"),
    ("dead_enclosing_object", scope, "live object"),
    ("uninitialized_program_storage", uninitialized, "program object is not yet initialized"),
    ("class_payload_reset_and_reengage", class_optional, None),
    ("class_payload_alias_after_reengage", class_optional.replace("if (fresh.value != 9)", "if (borrowed.value != 7)"), "invalidated lifetime"),
]
# Exercise the real standard-library implementation, including its generated
# union moves and placement reconstruction. Do not copy or substitute it.
views = pathlib.Path(__file__).resolve().parents[4] / "tests/15_library/views"
for name in ("optional", "optional_empty", "optional_mutable_payload", "optional_take", "optional_operator_access"):
    cases.append(("stdlib_" + name, (views / (name + ".cb")).read_text(), None))
for name, source, failure in cases:
    with tempfile.TemporaryDirectory(prefix="tagged-union-state-" + name) as folder:
        project = pathlib.Path(folder)
        (project / "main.cb").write_text(source)
        config = project / "cinnabar.yaml"
        config.write_text(manifest)
        result = subprocess.run([str(compiler), "--batch", "build", str(config), "app"],
            capture_output=True, text=True, timeout=60)
        binary = project / ".build/proof" / ("app.exe" if sys.platform == "win32" else "app")
        output = result.stdout + result.stderr
        if failure is None:
            assert result.returncode == 0, (name, output)
            assert subprocess.run([str(binary)], timeout=10).returncode == 0, name
        else:
            assert result.returncode != 0 and "CAT1010" in output and failure in output, (name, output)
            assert not binary.exists(), name
        print(name, "PASS", flush=True)

# Directory-provider implementations are private in a consuming static
# artifact. Their actual callers establish receiver state, while a genuine
# exported or address-taken boundary still needs independent verification.
provider_manifest = manifest.replace("type: executable", "type: static").replace("targets:", "providers:\n  - type: directory\n    path: providers\ntargets:")
provider = '''import <std::optional>;
export fn read(std::optional<i32>& slot) -> bool { return slot.has_value(); }
'''
static_good = '''import <std::optional>;
import <helper>;
export fn answer() -> i32 {
    std::optional<i32> slot;
    @slot.set(7);
    if (!read(slot)) { return 1; }
    @slot.reset();
    if (read(slot)) { return 2; }
    return 0;
}
'''
static_bad = static_good.replace("@slot.reset();", "i32 fallback = 0; i32& old = slot.value_or(fallback); @slot.reset();")\
    .replace("return 0;", "return old - 7;")
static_export = '''import <std::optional>;
import <helper>;
export fn inspect(std::optional<i32>& slot) -> bool { return read(slot); }
'''
static_address = '''import <std::optional>;
import <helper>;
using callback = (fn(std::optional<i32>&) -> bool)*;
export fn answer() -> i32 { callback fnptr = &read; return 0; }
'''
for name, source, failure in (
    ("private_provider_call_context", static_good, None),
    ("private_provider_call_rejects_stale_payload", static_bad, "invalidated lifetime"),
    ("exported_unknown_receiver", static_export, "live object"),
    ("address_taken_provider_receiver", static_address, "live object"),
):
    with tempfile.TemporaryDirectory(prefix="static-tagged-union-state-" + name) as folder:
        project = pathlib.Path(folder)
        helper = project / "providers/helper"
        helper.mkdir(parents=True)
        (helper / "main.cb").write_text('include <std>; include "api.cb"; module helper { import "api.cb"; }')
        (helper / "api.cb").write_text(provider)
        (project / "main.cb").write_text('include <std>; include <helper>; include "api.cb"; module app { import "api.cb"; }')
        (project / "api.cb").write_text(source)
        config = project / "cinnabar.yaml"
        config.write_text(provider_manifest)
        result = subprocess.run([str(compiler), "--batch", "build", str(config), "app"],
            capture_output=True, text=True, timeout=60)
        interface = project / ".build/proof/app.cbi"
        output = result.stdout + result.stderr
        if failure is None:
            assert result.returncode == 0 and interface.exists(), (name, output)
        else:
            assert result.returncode != 0 and "CAT1010" in output and failure in output, (name, output)
            assert not interface.exists(), name
        print(name, "PASS", flush=True)
