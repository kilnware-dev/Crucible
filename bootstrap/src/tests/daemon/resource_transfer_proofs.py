"""Rooted destruction debt through actual std::vector pointer storage."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()
repository = pathlib.Path(__file__).resolve().parents[4]
platform = "Windows" if sys.platform == "win32" else "Linux"
triple = "x86_64-pc-windows-msvc" if sys.platform == "win32" else "x86_64-unknown-linux-gnu"
manifest = f'''version: "2026.12"
defaults:
  profile: checked
  platform: native
platforms:
  native:
    triple: {triple}
    types:
      - std::platform::{platform}
profiles:
  checked:
    optimization: O0
    proofs: true
    tests: false
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - "{(repository / "libs").as_posix()}"
'''
positive = '''include <std>;
import <std::vector>;
import <std::memory>;
import <std::error>;
fn append(mut std::vector<mut i32*>& blocks) -> bool {
    mut void* raw = std::malloc(2 * #sizeof(i32), #alignof(i32)) ?? {
        case mut void* allocation: yield allocation;
        default: return false;
    };
    mut i32* block = (mut i32*)raw;
    @blocks.push_back(block) ?? {
        case void: yield;
        default: { std::free(block); return false; }
    };
    new i32(42) @ (block);
    return true;
}
fn main(i32 argc, char** argv) -> i32 {
    std::vector<mut i32*> blocks;
    if (!append(@blocks)) { return 0; }
    mut i32* block = blocks.data()[0];
    i32 value = *block;
    discard $*block;
    std::free(block);
    @blocks.clear();
    return value - 42;
}
'''
reserved = positive.replace('    if (!append(@blocks))', '    @blocks.reserve(2) ?? { case void: yield; default: return 0; };\n    if (!append(@blocks))')
removed = positive.replace('    return true;', '    @blocks.clear();\n    return true;')
interior = positive.replace('push_back(block)', 'push_back(block + 1)')
local_leak = positive[:positive.index('    mut i32* block = blocks.data()[0];')] + '    return 0;\n}\n'

cycle = '''include <std>;
import <std::memory>;
import <std::error>;
using slot_t = mut void*;
fn main(i32 argc, char** argv) -> i32 {
    mut void* first = std::malloc(#sizeof(slot_t), #alignof(slot_t)) ?? {
        case mut void* allocation: yield allocation;
        default: return 0;
    };
    mut void* second = std::malloc(#sizeof(slot_t), #alignof(slot_t)) ?? {
        case mut void* allocation: yield allocation;
        default: { std::free(first); return 0; }
    };
    mut slot_t* a = (mut slot_t*)first;
    mut slot_t* b = (mut slot_t*)second;
    new slot_t(second) @ (a);
    new slot_t(first) @ (b);
    return 0;
}
'''

cases = [
    ('new_backing_transitive_owner', positive, None),
    ('existing_backing_owner', reserved, None),
    ('removed_slot_cannot_transfer', removed, 'scope exit leaves constructed byte lifetimes undiscarded'),
    ('interior_pointer_is_not_a_base', interior, 'scope exit leaves constructed byte lifetimes undiscarded'),
    ('local_owner_remains_liable', local_leak, 'scope exit leaves constructed byte lifetimes undiscarded'),
    ('unrooted_cycle_cannot_transfer', cycle, 'scope exit leaves constructed byte lifetimes undiscarded'),
]
for name, code, diagnostic in cases:
    with tempfile.TemporaryDirectory(prefix='resource-transfer-' + name) as work:
        root = pathlib.Path(work)
        config = root / 'cinnabar.yaml'
        config.write_text(manifest)
        (root / 'main.cb').write_text(code)
        result = subprocess.run([str(compiler), '--batch', 'check', str(config), 'app'],
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        if diagnostic:
            assert result.returncode != 0 and 'CAT1010' in result.stdout, (name, result.stdout)
            assert diagnostic in result.stdout, (name, result.stdout)
        else:
            assert result.returncode == 0, (name, result.stdout)
        print(name, 'PASS', flush=True)
