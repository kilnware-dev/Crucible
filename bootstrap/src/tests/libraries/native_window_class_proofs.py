"""Focused semantic-only native callback registration capability witnesses.

No native target is linked or executed. These cases intentionally do not
claim the callback can be dispatched with arbitrary window state.
"""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
repo = Path(__file__).resolve().parents[4]
manifest = '''version: "2026.12"
project:
  name: NativeWindowClassProof
platforms:
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
defaults:
  platform: windows
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  clib:
    type: interface
    entry: libs/clib/main.cb
  windows:
    type: static
    entry: libs/windows/main.cb
  app:
    type: executable
    entry: app.cb
'''
base = r'''include <windows>;
import <windows>;
extern "system" fn procedure(win32::HWND window, win32::WindowMessage message,
    win32::WPARAM w_param, win32::LPARAM l_param) -> win32::LRESULT { return 0; }
fn main(i32 argc, char** argv) -> i32 {
    win32::HINSTANCE instance = win32::GetModuleHandleW(nullptr);
    if (instance == nullptr) { return 0; }
    wchar[2] name;
    name[0] = (wchar)65;
    name[1] = (wchar)0;
    win32::WNDCLASSW description;
    description.lpfnWndProc = &procedure;
    description.hInstance = instance;
    description.lpszClassName = &name[0];
    win32::ATOM atom = win32::RegisterClassW(&description);
    if ((u16)atom == 0) { return 0; }
    wchar* encoded = (wchar*)(usize)(u16)atom;
    BODY
}
'''
release = 'discard win32::UnregisterClassW(encoded, instance); return 0;'
# The explicit new names must be recognized in the declaration registry and
# lowered as proof-only intrinsics, never as ordinary callable native code.
old_intrinsic = r'''include <windows>;
import <windows>;
extern "intrinsic" fn abstract_require_window_class_registration(win32::WNDCLASSW* description);
fn main(i32 argc, char** argv) -> i32 { return 0; }
'''
ordinary_intrinsic = r'''include <windows>;
import <windows>;
extern "intrinsic" fn __abstract_require_window_class_registration(win32::WNDCLASSW* description);
fn main(i32 argc, char** argv) -> i32 {
    win32::WNDCLASSW description;
    __abstract_require_window_class_registration(&description);
    return 0;
}
'''
wrong_signature = r'''extern "intrinsic" fn __abstract_observe_window_class_registration(u32 token);
extern "C" abstract fn invalid_registration() -> u32 {
    u32 token = invalid_registration();
    __abstract_observe_window_class_registration(token);
    return token;
}
fn main(i32 argc, char** argv) -> i32 { discard invalid_registration(); return 0; }
'''
cases = [
    ('old-unprefixed-window-intrinsic-rejected', old_intrinsic, 'unknown compiler intrinsic'),
    ('prefixed-window-intrinsic-remains-proof-only', ordinary_intrinsic, 'abstract proof intrinsic is only valid in an abstract contract'),
    ('prefixed-window-intrinsic-exact-ABI-required', wrong_signature, 'invalid compiler intrinsic signature'),
    ('registered-exact-atom', base.replace('BODY', release), None),
    ('registration-requires-exact-callback', base.replace('description.lpfnWndProc = &procedure;',
        'description.lpfnWndProc = (win32::WNDPROC)(usize)1;').replace('BODY', release), 'CAT1010'),
    ('fabricated-atom-rejected', base.replace('(wchar*)(usize)(u16)atom', '(wchar*)(usize)1').replace('BODY', release), 'CAT1010'),
    ('altered-atom-rejected', base.replace('(wchar*)(usize)(u16)atom', '(wchar*)((usize)(u16)atom + 1)').replace('BODY', release), 'CAT1010'),
    ('class-atom-is-not-memory', base.replace('BODY', 'return (i32)*encoded;'), 'CAT1010'),
    ('retired-atom-rejected', base.replace('BODY', 'if (win32::UnregisterClassW(encoded, instance) == win32::BOOL::FALSE) { return 0; } ' + release), 'CAT1010'),
    ('failed-retirement-retains-atom', base.replace('BODY', 'if (win32::UnregisterClassW(encoded, instance) != win32::BOOL::FALSE) { return 0; } ' + release), None),
    ('wrong-instance-rejected', base.replace('BODY', 'discard win32::UnregisterClassW(encoded, nullptr); return 0;'), 'CAT1010'),
    ('invalid-icon-rejected', base.replace('description.hInstance = instance;',
        'description.hInstance = instance; description.hIcon = (win32::HICON)(usize)1;').replace('BODY', release), 'CAT1010'),
    ('invalid-brush-rejected', base.replace('description.hInstance = instance;',
        'description.hInstance = instance; description.hbrBackground = (win32::HBRUSH)(usize)1;').replace('BODY', release), 'CAT1010'),
    ('invalid-cursor-rejected', base.replace('description.hInstance = instance;',
        'description.hInstance = instance; description.hCursor = (win32::HCURSOR)(usize)1;').replace('BODY', release), 'CAT1010'),
    ('observed-system-arrow', base.replace('description.hInstance = instance;',
        'description.hInstance = instance; description.hCursor = win32::LoadCursorW(nullptr, (wchar*)(usize)32512);').replace('BODY', release), None),
    ('unsupported-style-rejected', base.replace('description.hInstance = instance;',
        'description.hInstance = instance; description.style = (win32::ClassStyle)1;').replace('BODY', release), 'CAT1010'),
    ('unrelated-native-after-registration-rejected', base.replace('BODY',
        'discard win32::GetCurrentProcess(); ' + release), 'CAT1010'),
]
with tempfile.TemporaryDirectory(prefix='crucible-window-class-') as directory:
    root = Path(directory)
    (root / 'cinnabar.yaml').write_text(manifest, encoding='utf-8')
    for lib in ('windows', 'clib', 'runtime'):
        shutil.copytree(repo / 'libs' / lib, root / 'libs' / lib)
    for name, body, diagnostic in cases:
        (root / 'app.cb').write_text(body, encoding='utf-8')
        result = subprocess.run([compiler, '--batch', 'check', 'cinnabar.yaml', 'app'],
                                cwd=root, capture_output=True, text=True, timeout=60)
        output = result.stdout + result.stderr
        print(name, 'exit', result.returncode, flush=True)
        assert (result.returncode == 0 if diagnostic is None else
                result.returncode != 0 and diagnostic in output), (name, output)
