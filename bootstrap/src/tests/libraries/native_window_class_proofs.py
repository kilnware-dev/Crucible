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
queue_seed = r'''include <windows>;
import <windows>;
fn main(i32 argc, char** argv) -> i32 {
    win32::MSG message;
    discard win32::PeekMessageW(&message, nullptr, (win32::UINT)0, (win32::UINT)0, 0);
    return 0;
}
'''
formed_callback = queue_seed.replace('fn main(', '''extern "system" fn procedure(win32::HWND window, win32::WindowMessage message,
    win32::WPARAM w_param, win32::LPARAM l_param) -> win32::LRESULT { return 0; }
fn main(''').replace('    win32::MSG message;', '    win32::WNDPROC address = &procedure;\n    win32::MSG message;').replace('    return 0;\n}', '    discard address; return 0;\n}')
exposed_output = queue_seed.replace('    win32::MSG message;',
    '    win32::desktop_rect bounds; discard win32::GetClientRect(nullptr, &bounds);\n    win32::MSG message;')
integer_exposed = queue_seed.replace('fn main(', '''extern "intrinsic" {
    template<typename value_t> fn abstract_observe_borrowed_value(mut value_t* pointer);
}
extern "C" abstract fn borrow_int(mut i32* source) -> mut i32* {
    mut i32* observed = borrow_int(source);
    abstract_observe_borrowed_value<i32>(observed);
    return observed;
}
extern "C" abstract fn observe_bits(usize bits) { observe_bits(bits); }
fn main(''').replace('    win32::MSG message;',
    '    mut i32 source = 7; observe_bits((usize)&source);\n    win32::MSG message;').replace('return 0;', 'discard borrow_int(&source); return 0;')
wrong_queue_abi = r'''using HWND = class HWND_t*;
class POINT { i32 x; i32 y; }
class MSG { HWND hwnd; u32 message; usize wParam; ptrdiff lParam; u32 time; POINT pt; u32 lPrivate; }
extern "intrinsic" fn __abstract_require_isolated_window_queue_seed(mut MSG* output);
extern "intrinsic" fn __abstract_observe_isolated_window_queue_seed(mut MSG* output, i32 status);
extern "system" abstract fn PeekMessageW(mut MSG* message, HWND window, u32 minimum, u32 maximum, u64 remove) -> i32 {
    __abstract_require_isolated_window_queue_seed(message);
    i32 status = PeekMessageW(message, window, minimum, maximum, remove);
    __abstract_observe_isolated_window_queue_seed(message, status);
    return status;
}
fn main(i32 argc, char** argv) -> i32 { MSG message; discard PeekMessageW(&message, nullptr, 0, 0, 0); return 0; }
'''
registered_strlen = base.replace('include <windows>;', 'include <windows>;\ninclude <clib>;\nimport <clib>;')
foreign_strlen_model = r'''extern "intrinsic" {
    fn abstract_read_cstring(char* text);
    fn abstract_observe_cstring_length(char* text, usize actual);
}
extern "C" abstract fn unrelated_strlen(char* text) -> usize {
    abstract_read_cstring(text);
    usize actual = unrelated_strlen(text);
    abstract_observe_cstring_length(text, actual);
    return actual;
}
'''
dpi_query = r'''include <windows>;
import <windows>;
fn main(i32 argc, char** argv) -> i32 {
    win32::desktop_dpi_context prior = win32::SetThreadDpiAwarenessContext((win32::desktop_dpi_context)(ptrdiff)-4);
    if (prior == nullptr) { return 0; }
    discard win32::SetThreadDpiAwarenessContext(prior);
    return 0;
}
'''
seed_before_name = ('{ win32::MSG message; discard win32::PeekMessageW(&message, nullptr, (win32::UINT)0, (win32::UINT)0, 0); } ')
queue_then_dpi_name = base.replace('win32::HINSTANCE instance =', seed_before_name + 'win32::HINSTANCE instance =').replace('wchar[2] name;', 'win32::desktop_dpi_context prior = win32::SetThreadDpiAwarenessContext((win32::desktop_dpi_context)(ptrdiff)-4); if (prior == nullptr) { return 0; } wchar[2] name;').replace('name[1] = (wchar)0;','').replace('description.hInstance = instance;', 'description.hInstance = instance; description.hCursor = win32::LoadCursorW(nullptr, (wchar*)(usize)32512);').replace('BODY',release)
# The zero at the end of a symbolic integral fill must survive only writes
# that provably leave it untouched. Exercise the actual native terminated
# file-path contract without registering any callback. This is a semantic-only witness; the checked CRT abort ends ownership.
zero_fill_name = r'''include <windows>;
include <clib>;
import <windows>;
import <clib>;
fn main(i32 argc, char** argv) -> i32 {
    i32 required = win32::MultiByteToWideChar(65001, 8, "abc", 3, nullptr, 0);
    if (required == 0 || required >= 1024) { return 0; }
    usize count = (usize)required + 1;
    mut wchar* name = (mut wchar*)clib::_aligned_malloc(count * #sizeof(wchar), 8);
    if (name == nullptr) { return 0; }
    for (usize index = 0; index < count; ++index) { new wchar(void) @ (name + index); }
    discard clib::memset(name, 0, count * #sizeof(wchar));
    discard win32::MultiByteToWideChar(65001, 8, "abc", 3, name, required);
    discard win32::CreateFileW(name, 0, 0, nullptr, 3, 128, nullptr);
    clib::abort(); return 0;
}
'''

creation_base = base.replace('include <windows>;\nimport <windows>;', 'include <windows>;\ninclude <clib>;\nimport <windows>;\nimport <clib>;')
creation_base = creation_base.replace('extern "system" fn procedure', 'class Payload { i32 value; }\nextern "system" fn procedure')
creation_base = creation_base.replace('-> win32::LRESULT { return 0; }', '-> win32::LRESULT { return 1; }')
creation_base = creation_base.replace('    win32::ATOM atom =', '''    mut Payload* owner = (mut Payload*)clib::malloc(#sizeof(Payload));
    if (owner == nullptr) { return 0; }
    new Payload() @ (owner);
    win32::ATOM atom =''')
creation_base = creation_base.replace('if ((u16)atom == 0) { return 0; }',
    'if ((u16)atom == 0) { discard $*owner; clib::free(owner); return 0; }')
creation_call = '''discard win32::CreateWindowExW(win32::ExtendedWindowStyle::NONE, encoded, L"Title",
    win32::WindowStyle::OVERLAPPEDWINDOW, 0, 0, 1, 1, nullptr, nullptr, instance, owner);
    return 0;'''
# The actual title pattern is an initialized wchar range of required+1
# code units. A native counted output may replace the first required units,
# but never the final zero. Use a symbolic size query, not fixed array cells.
# The owner's failure paths stay within the modeled retained-class CRT ABI.
dynamic_creation_base = creation_base.replace('clib::malloc(#sizeof(Payload))',
    'clib::_aligned_malloc(#sizeof(Payload), 8)').replace('clib::free(owner)', 'clib::_aligned_free(owner)')
dynamic_title = '''i32 required = win32::MultiByteToWideChar(65001, 8, "abc", 3, nullptr, 0);
    if (required == 0 || required >= 1024) {
        discard win32::UnregisterClassW(encoded, instance);
        discard $*owner; clib::_aligned_free(owner); return 0;
    }
    usize count = (usize)required + 1;
    mut wchar* title = (mut wchar*)clib::_aligned_malloc(count * #sizeof(wchar), 8);
    if (title == nullptr) {
        discard win32::UnregisterClassW(encoded, instance);
        discard $*owner; clib::_aligned_free(owner); return 0;
    }
    for (usize index = 0; index < count; ++index) { new wchar(void) @ (title + index); }
    discard clib::memset(title, 0, count * #sizeof(wchar));
    discard win32::MultiByteToWideChar(65001, 8, "abc", 3, title, required);
    ''' + creation_call.replace('L"Title"', 'title')

cases = [
    ('native-zero-fill-terminates-symbolic-range', zero_fill_name, None),
    ('native-zero-fill-rejects-nonzero', zero_fill_name.replace('memset(name, 0,', 'memset(name, 1,'), 'terminated native access requires a proved reachable zero'),
    ('native-zero-fill-rejects-full-overwrite', zero_fill_name.replace('name, required);', 'name, (i32)count);'), 'terminated native access requires a proved reachable zero'),
    ('native-zero-fill-rejects-tail-store', zero_fill_name.replace('name, required);', 'name, required); name[count-1]=(wchar)1;'), 'terminated native access requires a proved reachable zero'),
    ('native-zero-fill-rejects-empty-fill', zero_fill_name.replace('memset(name, 0, count * #sizeof(wchar))', 'memset(name, 0, 0)'), 'terminated native access requires a proved reachable zero'),
    ('native-zero-fill-rejects-partial-element', zero_fill_name.replace('memset(name, 0, count * #sizeof(wchar))', 'memset(name, 0, count * #sizeof(wchar)-1)'), 'terminated native access requires a proved reachable zero'),

    ('isolated-queue-dpi-arrow-preserve-compact-name', queue_then_dpi_name, None),
    ('unmodeled-msg-output-does-not-preserve-compact-name', base.replace('fn main(', '''extern "C" abstract fn retain_output(mut win32::MSG* output) { retain_output(output); }
fn main(''').replace('win32::HINSTANCE instance =', '{ win32::MSG message; retain_output(&message); } win32::HINSTANCE instance =').replace('name[1] = (wchar)0;','').replace('BODY',release), 'proved reachable zero'),
    ('queue-seed-rejects-prior-unknown-output-observer', queue_seed.replace('fn main(', '''extern "C" abstract fn retain_output(mut win32::MSG* output) { retain_output(output); }
fn main(''').replace('win32::MSG message;', '{ win32::MSG prior; retain_output(&prior); } win32::MSG message;'), 'native queue seed requires'),
    ('dpi-context-restores-observed-token', dpi_query, None),
    ('dpi-context-rejects-forged-token', dpi_query.replace('SetThreadDpiAwarenessContext(prior)', 'SetThreadDpiAwarenessContext((win32::desktop_dpi_context)(ptrdiff)-6)'), 'actual observed nonnull previous context token'),
    ('dpi-context-rejects-caller-storage', dpi_query.replace('discard win32::SetThreadDpiAwarenessContext(prior);', 'i32 local; discard win32::SetThreadDpiAwarenessContext((win32::desktop_dpi_context)&local);'), 'actual observed nonnull previous context token'),
    ('dpi-context-preserves-later-compact-name', base.replace('wchar[2] name;', 'win32::desktop_dpi_context prior = win32::SetThreadDpiAwarenessContext((win32::desktop_dpi_context)(ptrdiff)-4); if (prior == nullptr) { return 0; } wchar[2] name;').replace('name[1] = (wchar)0;','').replace('BODY',release), None),
    ('dpi-context-preserves-existing-compact-name', base.replace('name[1] = (wchar)0;', 'win32::desktop_dpi_context prior = win32::SetThreadDpiAwarenessContext((win32::desktop_dpi_context)(ptrdiff)-4); if (prior == nullptr) { return 0; }').replace('BODY',release), None),
    ('registered-compact-default-terminator', base.replace('name[1] = (wchar)0;','').replace('BODY',release), None),
    ('registered-compact-no-terminator', base.replace('name[1] = (wchar)0;', 'name[1] = (wchar)66;').replace('BODY',release), 'proved reachable zero'),
    ('registered-compact-terminator-before-start', base.replace('name[0] = (wchar)65;', 'name[0] = (wchar)0;').replace('name[1] = (wchar)0;', 'name[1] = (wchar)66;').replace('&name[0]','&name[1]').replace('BODY',release), 'proved reachable zero'),
    ('isolated-queue-seed-rejects-integer-exposure', integer_exposed, 'native queue seed requires'),
    ('isolated-queue-seed-exact-ABI-required', wrong_queue_abi, 'exact native PeekMessageW ABI'),
    ('isolated-queue-seed-forgets-prior-initialized-member', queue_seed.replace('win32::MSG message;',
        'win32::MSG message; message.time = (win32::DWORD)7;').replace('return 0;', 'return (i32)message.time;'), 'CAT1010'),
    ('isolated-queue-seed-before-registration', queue_seed, None),
    ('isolated-queue-seed-does-not-authorize-mutable-extern',
        queue_seed.replace('fn main(', 'extern "C" mut i32 counter;\nfn main(')
        .replace('return 0;', 'return counter;'), 'CAT1010'),
    ('isolated-queue-seed-forgets-output', queue_seed.replace('return 0;', 'return (i32)message.time;'), 'CAT1010'),
    ('isolated-queue-seed-message-removal-rejected', queue_seed.replace('(win32::UINT)0, 0);', '(win32::UINT)0, 1);'), 'PM_NOREMOVE'),
    ('isolated-queue-seed-rejects-formed-callback', formed_callback, 'no possible escaped Cinnabar callback'),
    ('isolated-queue-seed-rejects-exposed-mutable-output', exposed_output, 'native queue seed requires closed source with no possible escaped Cinnabar callback or native interference domain'),
    ('registered-native-strlen', registered_strlen.replace('BODY',
        'if (clib::strlen("abc") != 3) { mut i32* bad = nullptr; *bad = 1; } ' + release), None),
    ('registered-native-strlen-null-rejected', registered_strlen.replace('BODY',
        'discard clib::strlen(nullptr); ' + release), 'CAT1010'),
    ('registered-native-strlen-no-terminator-rejected', registered_strlen.replace('BODY',
        'char[1] text; text[0] = (char)65; discard clib::strlen(&text[0]); ' + release), 'CAT1010'),
    ('registered-foreign-string-lookalike-rejected', base.replace('fn main(', foreign_strlen_model + '\nfn main(')
        .replace('BODY', 'discard unrelated_strlen("abc"); ' + release), 'native operation while a window callback is retained'),
    ('registered-explicit-string-effect-wrong-native-role', base.replace('fn main(',
        foreign_strlen_model.replace('abstract_read_cstring', '__abstract_require_nonretaining_cstring_read') + '\nfn main(')
        .replace('BODY', 'discard unrelated_strlen("abc"); ' + release), 'CAT1010'),
    ('registered-counted-utf8-actual-query', base.replace('BODY',
        'char[3] text; text[0]=(char)65; text[1]=(char)66; text[2]=(char)67; discard win32::MultiByteToWideChar(65001,8,&text[0],3,nullptr,0); ' + release), None),
    ('registered-counted-utf8-output', base.replace('BODY',
        'wchar[3] output; i32 count=win32::MultiByteToWideChar(65001,8,"abc",3,&output[0],3); if (count==3) { discard output[2]; } ' + release), None),
    ('registered-counted-utf8-null-source-rejected', base.replace('BODY',
        'discard win32::MultiByteToWideChar(65001,8,nullptr,3,nullptr,0); ' + release), 'CAT1010'),
    ('registered-counted-utf8-uninitialized-source-rejected', registered_strlen.replace('    win32::HINSTANCE instance',
        '    mut char* text=(mut char*)clib::malloc(1); if (text==nullptr) { return 0; } new char(void) @ (text);\n    win32::HINSTANCE instance')
        .replace('if (instance == nullptr) { return 0; }', 'if (instance == nullptr) { discard $*text; clib::free(text); return 0; }')
        .replace('if ((u16)atom == 0) { return 0; }', 'if ((u16)atom == 0) { discard $*text; clib::free(text); return 0; }')
        .replace('BODY', 'discard win32::MultiByteToWideChar(65001,8,text,1,nullptr,0); ' + release), 'initialized typed prefix'),
    ('registered-counted-utf8-size-query-nonnull-rejected', base.replace('BODY',
        'wchar[1] output; discard win32::MultiByteToWideChar(65001,8,"abc",3,&output[0],0); ' + release), 'CAT1010'),
    ('registered-counted-utf8-invalid-flags-rejected', base.replace('BODY',
        'discard win32::MultiByteToWideChar(65001,1,"abc",3,nullptr,0); ' + release), 'CAT1010'),
    ('registered-counted-utf8-small-destination-rejected', base.replace('BODY',
        'wchar[1] output; discard win32::MultiByteToWideChar(65001,8,"abc",3,&output[0],3); ' + release), 'CAT1010'),
    ('registered-counted-utf8-overlapping-destination-rejected', base.replace('BODY',
        'wchar[3] output; output[0]=(wchar)65; discard win32::MultiByteToWideChar(65001,8,(char*)&output[0],1,&output[0],3); ' + release), 'CAT1010'),
    ('registered-default-aligned-crt-allocation-release', registered_strlen.replace('BODY',
        'mut void* storage=clib::_aligned_malloc(16,8); if (storage!=nullptr) { clib::_aligned_free(storage); } ' + release), None),
    ('registered-default-aligned-crt-free-null', registered_strlen.replace('BODY',
        'clib::_aligned_free(nullptr); ' + release), None),
    ('registered-aligned-crt-zero-size-rejected', registered_strlen.replace('BODY',
        'discard clib::_aligned_malloc(0,8); ' + release), 'proved nonzero byte count'),
    ('registered-aligned-crt-invalid-alignment-rejected', registered_strlen.replace('BODY',
        'discard clib::_aligned_malloc(16,3); ' + release), 'positive power of two'),
    ('registered-aligned-crt-double-release-rejected', registered_strlen.replace('BODY',
        'mut void* storage=clib::_aligned_malloc(16,8); if (storage!=nullptr) { clib::_aligned_free(storage); clib::_aligned_free(storage); } ' + release), 'live resource'),
    ('registered-aligned-crt-live-object-release-rejected', registered_strlen.replace('BODY',
        'mut void* storage=clib::_aligned_malloc(16,8); if (storage!=nullptr) { new char() @ ((mut char*)storage); clib::_aligned_free(storage); } ' + release), 'placement-constructed objects'),
    ('registered-aligned-crt-wrong-family-rejected', registered_strlen.replace('    win32::HINSTANCE instance',
        '    mut void* wrong=clib::malloc(16); if (wrong==nullptr) { return 0; }\n    win32::HINSTANCE instance')
        .replace('if (instance == nullptr) { return 0; }', 'if (instance == nullptr) { clib::free(wrong); return 0; }')
        .replace('if ((u16)atom == 0) { return 0; }', 'if ((u16)atom == 0) { clib::free(wrong); return 0; }')
        .replace('BODY', 'clib::_aligned_free(wrong); ' + release), 'aligned_heap provenance'),
    ('registered-crt-handler-configuration-rejected', registered_strlen.replace('fn main(',
        'extern "C" abstract fn _set_new_mode(i32 mode) -> i32 { return _set_new_mode(mode); }\nfn main(')
        .replace('    win32::HINSTANCE instance', '    discard _set_new_mode(1);\n    win32::HINSTANCE instance')
        .replace('BODY', release), 'CRT allocator callback configuration requires a checked interference contract'),
    ('registered-counted-wchar-tail-fill', registered_strlen.replace('BODY',
        'mut wchar* storage=(mut wchar*)clib::_aligned_malloc(6,8); if (storage!=nullptr) { '
        'for (usize i=0; i<3; ++i) { new wchar(void) @ (storage+i); } '
        'mut void* observed=clib::memset(storage,0,6); if(observed!=(mut void*)storage){mut i32* bad=nullptr;*bad=1;} discard storage[2]; '
        'for (usize i=0; i<3; ++i) { discard $(storage[i]); } clib::_aligned_free(storage); } ' + release), None),
    ('registered-counted-fill-out-of-bounds-rejected', registered_strlen.replace('BODY',
        'wchar[1] storage; clib::memset(&storage[0],0,4); ' + release), 'CAT1010'),
    ('registered-counted-fill-readonly-rejected', registered_strlen.replace('BODY',
        'clib::memset((mut void*)L"abc",0,2); ' + release), 'pointer cast cannot remove readonly qualification'),
    ('registered-pure-thread-id-query', base.replace('BODY', 'discard win32::GetCurrentThreadId(); ' + release), None),
    ('registered-pure-last-error-query', base.replace('BODY', 'discard win32::GetLastError(); ' + release), None),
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
    ('arrow-claim-rejects-unrelated-provider', r'''include <windows>;
import <windows>;
extern "intrinsic" fn __abstract_require_system_arrow_query(win32::HINSTANCE instance, wchar* ordinal);
extern "system" abstract fn unrelated_arrow(win32::HINSTANCE instance, wchar* ordinal) -> win32::HCURSOR {
    __abstract_require_system_arrow_query(instance, ordinal);
    return unrelated_arrow(instance, ordinal);
}
fn main(i32 argc, char** argv) -> i32 { discard unrelated_arrow(nullptr, (wchar*)(usize)32512); return 0; }
''', 'system-arrow query claim requires'),
    ('observed-system-arrow', base.replace('description.hInstance = instance;',
        'description.hInstance = instance; description.hCursor = win32::LoadCursorW(nullptr, (wchar*)(usize)32512);').replace('BODY', release), None),
    ('unsupported-style-rejected', base.replace('description.hInstance = instance;',
        'description.hInstance = instance; description.style = (win32::ClassStyle)1;').replace('BODY', release), 'CAT1010'),
    ('actual-first-creation-replay-remains-fail-closed', creation_base.replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-checks-reentrant-default-closure', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { if ((u32)message==0x81) { return 1; } return win32::DefWindowProcW(window,message,w_param,l_param); }').replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-rejects-altered-default-message', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { if ((u32)message==0x81) { return 1; } return win32::DefWindowProcW(window,(win32::WindowMessage)0,w_param,l_param); }').replace('BODY', creation_call),
        'native default dispatch requires the original delivered HWND and message arguments'),
    ('creation-replay-rejects-altered-default-data', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { if ((u32)message==0x81) { return 1; } return win32::DefWindowProcW(window,message,0,l_param); }').replace('BODY', creation_call),
        'native default dispatch requires the original delivered HWND and message arguments'),
    ('creation-replay-rejects-forged-default-hwnd', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { if ((u32)message==0x81) { return 1; } return win32::DefWindowProcW(nullptr,message,w_param,l_param); }').replace('BODY', creation_call),
        'native default dispatch requires the original delivered HWND and message arguments'),
    ('creation-replay-checks-exact-wake-address', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { u32 flag=0; win32::WakeByAddressSingle(&flag); win32::WakeByAddressAll(&flag); if (flag!=0) { i32* bad=nullptr; discard *bad; } return 1; }').replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-rejects-null-wake-address', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::WakeByAddressSingle(nullptr); return 1; }').replace('BODY', creation_call),
        'scoped native wake requires an exact live unexposed scalar address'),
    ('creation-replay-checks-position-recursive-relation', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { if ((u32)message!=0x81) { discard win32::SetWindowPos(window,nullptr,0,0,1,1,0x14); } return 1; }').replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-rejects-unscoped-position-hwnd', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { if ((u32)message!=0x81) { discard win32::SetWindowPos(nullptr,nullptr,0,0,1,1,0x14); } return 1; }').replace('BODY', creation_call),
        'native position/capture dispatch requires the original callback HWND'),
    ('creation-replay-rejects-position-zorder-change', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { if ((u32)message!=0x81) { discard win32::SetWindowPos(window,window,0,0,1,1,0); } return 1; }').replace('BODY', creation_call),
        'reentrant SetWindowPos requires null insert-after'),
    ('creation-replay-rejects-nonpositive-position', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { if ((u32)message!=0x81) { discard win32::SetWindowPos(window,nullptr,0,0,0,1,0x14); } return 1; }').replace('BODY', creation_call),
        'reentrant SetWindowPos requires null insert-after'),
    ('creation-replay-checks-capture-recursive-relation', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { if ((u32)message!=0x81) { discard win32::SetCapture(window); discard win32::ReleaseCapture(); } return 1; }').replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-rejects-forged-capture-hwnd', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { if ((u32)message!=0x81) { discard win32::SetCapture(nullptr); } return 1; }').replace('BODY', creation_call),
        'native position/capture dispatch requires the original callback HWND'),
    ('creation-replay-checks-client-rect-actual-success', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::desktop_rect bounds; if (win32::GetClientRect(window,&bounds)!=win32::BOOL::FALSE) { if (bounds.left!=0 || bounds.top!=0 || bounds.right<0 || bounds.bottom<0) { i32* bad=nullptr; discard *bad; } discard bounds.right-bounds.left; discard bounds.bottom-bounds.top; } return 1; }').replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-rejects-failed-client-rect-read', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::desktop_rect bounds; if (win32::GetClientRect(window,&bounds)==win32::BOOL::FALSE) { discard bounds.left; } return 1; }').replace('BODY', creation_call),
        'load requires initialized'),
    ('creation-replay-rejects-forged-client-rect-hwnd', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::desktop_rect bounds; discard win32::GetClientRect(nullptr,&bounds); return 1; }').replace('BODY', creation_call),
        'scoped native window query requires the actual callback HWND identity'),
    ('creation-replay-rejects-null-client-rect-output', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { discard win32::GetClientRect(window,nullptr); return 1; }').replace('BODY', creation_call),
        'scoped client-coordinate query requires independent live local record output'),
    ('creation-replay-checks-screen-point-and-key-state', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::POINT point; point.x=7; point.y=9; if (win32::ScreenToClient(window,&point)!=win32::BOOL::FALSE) { discard point.x; discard point.y; } discard win32::GetKeyState(0x10); discard win32::GetCapture(); discard win32::GetDpiForWindow(window); discard win32::IsWindow(window); return 1; }').replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-rejects-failed-screen-point-read', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::POINT point; point.x=7; point.y=9; if (win32::ScreenToClient(window,&point)==win32::BOOL::FALSE) { discard point.x; } return 1; }').replace('BODY', creation_call),
        'load requires initialized'),
    ('creation-replay-checks-scoped-owner-thread-query', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { discard win32::GetWindowThreadProcessId(window, nullptr); discard win32::GetCurrentProcess(); discard win32::GetWindowLongPtrW(window, -21); return 1; }').replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-last-error-is-actual-thread-status', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::SetLastError((win32::DWORD)7); if ((u32)win32::GetLastError()!=7) { mut i32* bad=nullptr; *bad=1; } return 1; }').replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-forgets-status-after-other-native-call', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::SetLastError((win32::DWORD)0); discard win32::GetWindowThreadProcessId(window, nullptr); if ((u32)win32::GetLastError()!=0) { mut i32* bad=nullptr; *bad=1; } return 1; }').replace('BODY', creation_call),
        'null has no such proof'),
    ('creation-replay-userdata-keeps-actual-status-branches', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { ptrdiff token=1; ++token; win32::SetLastError((win32::DWORD)0); ptrdiff previous=win32::SetWindowLongPtrW(window,-21,token); if (previous!=0) { discard win32::SetWindowLongPtrW(window,-21,previous); return 0; } if ((u32)win32::GetLastError()==0) { return 1; } return 0; }').replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-userdata-zero-success-remains-reachable', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::SetLastError((win32::DWORD)0); ptrdiff previous=win32::SetWindowLongPtrW(window,-21,7); if (previous==0 && (u32)win32::GetLastError()==0) { mut i32* bad=nullptr; *bad=1; } return 1; }').replace('BODY', creation_call),
        'null has no such proof'),
    ('creation-replay-userdata-zero-failure-remains-reachable', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::SetLastError((win32::DWORD)0); ptrdiff previous=win32::SetWindowLongPtrW(window,-21,7); if (previous==0 && (u32)win32::GetLastError()!=0) { mut i32* bad=nullptr; *bad=1; } return 1; }').replace('BODY', creation_call),
        'null has no such proof'),
    ('creation-replay-userdata-rejects-wrong-slot', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { discard win32::SetWindowLongPtrW(window,-4,1); return 1; }').replace('BODY', creation_call),
        'scoped native setter permits only GWLP_USERDATA'),
    ('creation-replay-userdata-rejects-forged-hwnd', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { discard win32::SetWindowLongPtrW((win32::HWND)(usize)1,-21,7); return 1; }').replace('BODY', creation_call),
        'native userdata assignment requires the actual scoped callback HWND'),
    ('creation-replay-userdata-rejects-pointer-bits', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { i32 local; ptrdiff token=(ptrdiff)(usize)&local; discard win32::SetWindowLongPtrW(window,-21,token); return 1; }').replace('BODY', creation_call),
        'native userdata assignment requires source scalar data'),
    ('creation-replay-userdata-rejects-narrowed-pointer-bits', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { i32 local; usize bits=(usize)&local; if (bits==7) { ptrdiff token=(ptrdiff)bits; discard win32::SetWindowLongPtrW(window,-21,token); } return 1; }').replace('BODY', creation_call),
        'native userdata assignment requires source scalar data'),
    ('creation-replay-userdata-rejects-no-callback', base.replace('BODY',
        'discard win32::SetWindowLongPtrW(nullptr,-21,7); ' + release), 'native userdata assignment requires an actual scoped retained window callback'),
    ('creation-replay-rejects-process-output', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { u32 output; discard win32::GetWindowThreadProcessId(window, &output); return 1; }').replace('BODY', creation_call),
        'scoped native owner-thread query requires null process output'),
    ('creation-replay-rejects-non-userdata-slot', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { discard win32::GetWindowLongPtrW(window, -4); return 1; }').replace('BODY', creation_call),
        'scoped native query permits only GWLP_USERDATA'),
    ('creation-replay-checks-scoped-self-snapshot', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::desktop_rect snapshot; usize copied=0; if (win32::ReadProcessMemory(win32::GetCurrentProcess(), (void*)l_param, &snapshot, #sizeof(usize), &copied) != win32::BOOL::FALSE) { discard snapshot.left; discard copied; } return 1; }').replace('BODY', creation_call),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-rejects-wrong-snapshot-length', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::desktop_rect snapshot; usize copied=0; discard win32::ReadProcessMemory(win32::GetCurrentProcess(), (void*)l_param, &snapshot, 3, &copied); return 1; }').replace('BODY', creation_call),
        'scoped native snapshot requires the actual self-process token and exact scalar snapshot length'),
    ('creation-replay-rejects-forged-process-sentinel', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::desktop_rect snapshot; usize copied=0; discard win32::ReadProcessMemory((win32::HANDLE)(ptrdiff)-1, (void*)l_param, &snapshot, #sizeof(usize), &copied); return 1; }').replace('BODY', creation_call),
        'scoped native snapshot requires the actual self-process token and exact scalar snapshot length'),
    ('creation-replay-does-not-initialize-failed-snapshot', creation_base.replace('-> win32::LRESULT { return 1; }',
        '-> win32::LRESULT { win32::desktop_rect snapshot; usize copied=0; if (win32::ReadProcessMemory(win32::GetCurrentProcess(), (void*)l_param, &snapshot, #sizeof(usize), &copied) == win32::BOOL::FALSE) { return (win32::LRESULT)snapshot.left; } return 1; }').replace('BODY', creation_call),
        'load requires initialized'),
    ('creation-replay-preserves-dynamic-zero-tail', dynamic_creation_base.replace('BODY', dynamic_title),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-rejects-nonzero-dynamic-tail', dynamic_creation_base.replace('BODY', dynamic_title.replace(
        'clib::memset(title, 0,', 'clib::memset(title, 1,')), 'terminated native access requires a proved reachable zero'),
    ('creation-replay-rejects-full-capacity-write', dynamic_creation_base.replace('BODY', dynamic_title.replace(
        'title, required);', 'title, (i32)count);')), 'terminated native access requires a proved reachable zero'),
    ('creation-replay-rejects-overwritten-tail', dynamic_creation_base.replace('BODY', dynamic_title.replace(
        'discard win32::CreateWindowExW', 'title[(usize)required] = (wchar)1; discard win32::CreateWindowExW')),
        'terminated native access requires a proved reachable zero'),
    ('creation-replay-rejects-zero-count-fill', dynamic_creation_base.replace('BODY', dynamic_title.replace(
        'clib::memset(title, 0, count * #sizeof(wchar))', 'clib::memset(title, 0, 0)')),
        'terminated native access requires a proved reachable zero'),
    ('creation-replay-rejects-partial-tail-fill', dynamic_creation_base.replace('BODY', dynamic_title.replace(
        'clib::memset(title, 0, count * #sizeof(wchar))', 'clib::memset(title, 0, count * #sizeof(wchar) - 1)')),
        'terminated native access requires a proved reachable zero'),
    ('creation-replay-rejects-unterminated-title', creation_base.replace('BODY', creation_call.replace(
        'discard win32::CreateWindowExW', 'wchar[1] badtitle; badtitle[0]=(wchar)65; discard win32::CreateWindowExW').replace('L"Title"', '&badtitle[0]')),
        'terminated native access requires a proved reachable zero'),
    ('creation-replay-rejects-previously-exposed-owner', creation_base.replace('extern "system" fn procedure',
        'extern "C" abstract fn escape_owner(mut void* pointer) { escape_owner(pointer); }\nextern "system" fn procedure').replace('    mut Payload* owner = (mut Payload*)clib::malloc(#sizeof(Payload));\n    if (owner == nullptr) { return 0; }\n    new Payload() @ (owner);\n', '').replace('    win32::HINSTANCE instance =', '    mut Payload* owner = (mut Payload*)clib::malloc(#sizeof(Payload));\n    if (owner == nullptr) { return 0; }\n    new Payload() @ (owner); escape_owner((mut void*)owner);\n    win32::HINSTANCE instance =').replace('BODY',creation_call),
        'native creation context must retain one actual live independent placed object'),
    ('native-creation-rejects-invented-owner', creation_base.replace('BODY', creation_call.replace('instance, owner',
        'instance, (mut void*)(usize)1')), 'existing complete retained typed owner'),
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


    # The same C symbol and ordinary native-fill claim do not independently
    # establish non-dispatch or nonretention authority.
    common_provider=root/'libs'/'clib'/'common.cb'
    original=common_provider.read_text(encoding='utf-8')
    replacement=original.replace('__abstract_require_nonretaining_fill(destination, value, size);','')
    assert replacement!=original
    common_provider.write_text(replacement, encoding='utf-8')
    (root/'app.cb').write_text(registered_strlen.replace('BODY',
        'wchar[3] storage; clib::memset(&storage[0],0,6); ' + release), encoding='utf-8')
    result=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,capture_output=True,text=True,timeout=60)
    output=result.stdout+result.stderr
    print('registered-same-native-fill-without-effect-rejected','exit',result.returncode,flush=True)
    assert result.returncode!=0 and 'native operation while a window callback is retained' in output,output
    common_provider.write_text(original,encoding='utf-8')

    # Existing aligned-heap allocation/removal claims by themselves do not
    # establish non-dispatch. Removing the explicit trusted default-CRT
    # effect leaves the identical native symbols ineligible while retained.
    aligned_provider=root/'libs'/'clib'/'platform'/'windows'/'main.cb'
    original=aligned_provider.read_text(encoding='utf-8')
    replacement=original.replace('__abstract_require_default_aligned_crt_allocation(size, alignment);','').replace('__abstract_require_default_aligned_crt_release(ptr);','')
    assert replacement!=original
    aligned_provider.write_text(replacement, encoding='utf-8')
    (root/'app.cb').write_text(registered_strlen.replace('BODY',
        'mut void* storage=clib::_aligned_malloc(16,8); if (storage!=nullptr) { clib::_aligned_free(storage); } ' + release), encoding='utf-8')
    result=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,capture_output=True,text=True,timeout=60)
    output=result.stdout+result.stderr
    print('registered-same-native-aligned-crt-without-effect-rejected','exit',result.returncode,flush=True)
    assert result.returncode!=0 and 'native operation while a window callback is retained' in output,output
    aligned_provider.write_text(original,encoding='utf-8')

    # The same exact conversion symbol and ordinary counted read/write
    # guarantees without its explicit native effect remain disallowed.
    types_source = root / 'libs' / 'windows' / 'types.cb'
    original = types_source.read_text(encoding='utf-8')
    replacement = original.replace('__abstract_require_nonretaining_utf8_conversion(code_page, flags, source, source_count, destination, destination_count);',
        'abstract_read_elements<char, i32>(source, source_count); abstract_require_writable_elements<wchar, i32>(destination, destination_count);')
    assert replacement != original
    types_source.write_text(replacement, encoding='utf-8')
    (root / 'app.cb').write_text(base.replace('BODY', 'discard win32::MultiByteToWideChar(65001,8,"abc",3,nullptr,0); ' + release), encoding='utf-8')
    result = subprocess.run([compiler, '--batch', 'check', 'cinnabar.yaml', 'app'], cwd=root,
                            capture_output=True, text=True, timeout=60)
    output = result.stdout + result.stderr
    print('registered-same-native-utf8-without-effect-rejected', 'exit', result.returncode, flush=True)
    assert result.returncode != 0 and 'native operation while a window callback is retained' in output, output
    types_source.write_text(original, encoding='utf-8')

    # Keep the actual C symbol, exact ABI and original read/length claims,
    # but omit the explicit trusted nonretention/non-dispatch effect. The
    # same-symbol replacement must not be admitted under retained callbacks.
    clib_source = root / 'libs' / 'clib' / 'common.cb'
    original = clib_source.read_text(encoding='utf-8')
    replacement = original.replace('__abstract_require_nonretaining_cstring_read(text);', 'abstract_read_cstring(text);')
    assert replacement != original
    clib_source.write_text(replacement, encoding='utf-8')
    (root / 'app.cb').write_text(registered_strlen.replace('BODY', 'discard clib::strlen("abc"); ' + release), encoding='utf-8')
    result = subprocess.run([compiler, '--batch', 'check', 'cinnabar.yaml', 'app'], cwd=root,
                            capture_output=True, text=True, timeout=60)
    output = result.stdout + result.stderr
    print('registered-same-native-strlen-without-effect-rejected', 'exit', result.returncode, flush=True)
    assert result.returncode != 0 and 'native operation while a window callback is retained' in output, output

# The producer must source-defer a wrapper whose native effect exceeds the
# old ByteContract summary. Its actual imported source is then replayed
# under the retained class instead of assuming any imported native binding
# is nondispatching. This is the same shape as std::bytes::zero.
with tempfile.TemporaryDirectory(prefix='crucible-window-fill-wrapper-') as directory:
    root=Path(directory)
    project=manifest.replace('  app:\n','  producer:\n    type: static\n    entry: producer.cb\n  app:\n')
    (root/'cinnabar.yaml').write_text(project,encoding='utf-8')
    for lib in ('windows','clib','runtime'):
        shutil.copytree(repo/'libs'/lib,root/'libs'/lib)
    (root/'producer.cb').write_text('include <clib>; module producer { include "fill.cb"; import "fill.cb"; }',encoding='utf-8')
    (root/'fill.cb').write_text('import <clib>; namespace fill_demo { export fn zero(mut void* destination, usize size) { if(size==0){return;} clib::memset(destination,0,size); } }',encoding='utf-8')
    (root/'app.cb').write_text(registered_strlen.replace('fn main(', 'include <producer>;\nimport <producer>;\nfn main(').replace('BODY',
        # Match the real vector<wchar> tail and the preceding direct positive:
        # separately constructed live scalar objects in aligned backing.
        # Fixed stack wide-array byte representation is a separate precision
        # limitation (not an invalid native fill and not this CBI witness).
        'mut wchar* storage=(mut wchar*)clib::_aligned_malloc(6,8); if (storage!=nullptr) { '
        'for (usize i=0; i<3; ++i) { new wchar(void) @ (storage+i); } '
        'fill_demo::zero(storage,6); discard storage[2]; '
        'for (usize i=0; i<3; ++i) { discard $(storage[i]); } clib::_aligned_free(storage); } ' + release),encoding='utf-8')
    result=subprocess.run([compiler,'--batch','build','cinnabar.yaml','producer'],cwd=root,capture_output=True,text=True,timeout=60)
    assert result.returncode==0,result.stdout+result.stderr
    result=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=root,capture_output=True,text=True,timeout=60)
    print('registered-source-deferred-counted-fill-wrapper','exit',result.returncode,flush=True)
    assert result.returncode==0,result.stdout+result.stderr

# Materialization receipts preserve a private source-owned global in the
# final executable even though its declared owner is an imported library.
# Retained foreign storage cannot be relabeled as such a private identity.
queue_global_source = r'''namespace queue_globals {
    using opaque_token = class opaque_token_t*;
    mut opaque_token instance;
    export fn instance_is_null() -> bool { return instance == nullptr; }
}'''
queue_global_main = queue_seed.replace('fn main(', 'include <producer>;\nimport <producer>;\nfn main(').replace(
    'return 0;', 'if (!queue_globals::instance_is_null()) { mut i32* bad = nullptr; *bad = 1; } return 0;')
for name, producer, expected in (
    ('isolated-queue-materialized-private-global', queue_global_source, None),
    ('isolated-queue-retained-native-global-rejected', queue_global_source.replace('mut opaque_token instance;',
        'extern "C" mut opaque_token instance;'), 'CAT1010'),
):
    with tempfile.TemporaryDirectory(prefix='crucible-window-source-global-') as directory:
        root = Path(directory)
        project = manifest.replace('  app:\n', '  producer:\n    type: static\n    entry: producer.cb\n  app:\n')
        (root / 'cinnabar.yaml').write_text(project, encoding='utf-8')
        for lib in ('windows', 'clib', 'runtime'):
            shutil.copytree(repo / 'libs' / lib, root / 'libs' / lib)
        (root / 'producer.cb').write_text('module producer { include "globals.cb"; import "globals.cb"; }', encoding='utf-8')
        (root / 'globals.cb').write_text(producer, encoding='utf-8')
        (root / 'app.cb').write_text(queue_global_main, encoding='utf-8')
        result = subprocess.run([compiler, '--batch', 'build', 'cinnabar.yaml', 'app'], cwd=root,
                                capture_output=True, text=True, timeout=60)
        output = result.stdout + result.stderr
        print(name, 'exit', result.returncode, flush=True)
        assert (result.returncode == 0 if expected is None else result.returncode != 0 and expected in output), (name, output)

# A private imported ABI function is source-only until actual dispatch. A
# valid registration without window creation cannot invoke its WndProc. A
# direct invocation or a second unclassified escape must still reject the
# deliberately impossible callback body even in a closed executable.
producer_source = r'''import <windows>;
namespace registration_demo {
    extern "system" fn callback(win32::HWND window, win32::WindowMessage message,
        win32::WPARAM w_param, win32::LPARAM l_param) -> win32::LRESULT {
        mut i32* impossible = nullptr;
        return (win32::LRESULT)*impossible;
    }
    export fn register_class(win32::HINSTANCE instance, wchar* name) -> win32::ATOM {
        win32::WNDCLASSW description;
        description.lpfnWndProc = &callback;
        description.hInstance = instance;
        description.lpszClassName = name;
        return win32::RegisterClassW(&description);
    }
    export fn register_and_return_record(win32::HINSTANCE instance, wchar* name) -> win32::WNDCLASSW {
        win32::WNDCLASSW description;
        description.lpfnWndProc = &callback;
        description.hInstance = instance;
        description.lpszClassName = name;
        discard win32::RegisterClassW(&description);
        return $description;
    }
    export fn callback_address() -> win32::WNDPROC { return &callback; }
    export fn invoke_direct() -> win32::LRESULT {
        return callback(nullptr, (win32::WindowMessage)0, 0, 0);
    }
}
'''
registration_main = r'''include <windows>;
import <windows>;
include <producer>;
import <producer>;
fn main(i32 argc, char** argv) -> i32 {
    win32::HINSTANCE instance = win32::GetModuleHandleW(nullptr);
    if (instance == nullptr) { return 0; }
    win32::ATOM atom = registration_demo::register_class(instance, L"Class");
    if ((u16)atom == 0) { return 0; }
    BODY
    discard win32::UnregisterClassW((wchar*)(usize)(u16)atom, instance);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='crucible-window-context-') as directory:
    root = Path(directory)
    project = manifest.replace('  app:\n', '  producer:\n    type: static\n    entry: producer.cb\n  app:\n')
    (root / 'cinnabar.yaml').write_text(project, encoding='utf-8')
    for lib in ('windows', 'clib', 'runtime'):
        shutil.copytree(repo / 'libs' / lib, root / 'libs' / lib)
    (root / 'producer.cb').write_text('module producer { include "registration.cb"; import "registration.cb"; }', encoding='utf-8')
    (root / 'registration.cb').write_text('include <windows>;\n'+producer_source, encoding='utf-8')
    result = subprocess.run([compiler, '--batch', 'build', 'cinnabar.yaml', 'producer'], cwd=root,
                            capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stdout + result.stderr
    for name, body, expected in (
        ('private-registration-does-not-invoke-callback', '', None),
        ('direct-invocation-proves-callback', 'discard registration_demo::invoke_direct();', 'CAT1010'),
        ('unclassified-address-still-requires-proof', 'win32::WNDPROC escaped = registration_demo::callback_address();', 'CAT1010'),
        ('consumed-record-load-still-requires-proof', 'win32::WNDCLASSW escaped = registration_demo::register_and_return_record(instance, L"OtherClass");', 'CAT1010'),
        ('unmodeled-native-dispatch-still-rejected', 'win32::MSG msg; discard win32::PeekMessageW(&msg, nullptr, (win32::UINT)0, (win32::UINT)0, 0);', 'CAT1010'),
    ):
        application = registration_main.replace('BODY', body)
        if name == 'consumed-record-load-still-requires-proof':
            # Do not let a second attempted registration fail for an unrelated
            # retained-class reason. The actual escaped record is the only one.
            application = registration_main.split('    win32::ATOM atom =', 1)[0] + body + '\n    return 0;\n}\n'
        (root / 'app.cb').write_text(application, encoding='utf-8')
        result = subprocess.run([compiler, '--batch', 'check', 'cinnabar.yaml', 'app'], cwd=root,
                                capture_output=True, text=True, timeout=60)
        output = result.stdout + result.stderr
        print(name, 'exit', result.returncode, flush=True)
        assert (result.returncode == 0 if expected is None else result.returncode != 0 and expected in output), (name, output)
        if name == 'consumed-record-load-still-requires-proof':
            assert 'null has no such proof' in output and 'registration_demo::callback' in output, (name, output)


# A compiler-owned current-thread source TLS slot may retain an actual
# source pointer without making it a foreign native pointer. The producer
# must be genuinely source-materialized, not an ordinary exported TLS ABI.
# Retention of the slot's address by a native call still poisons the owner.
tls_source = r'''include <windows>; import <windows>;
namespace window_tls {
    export class Point { public: i32 x; i32 y; }
    export class Payload { public: i32 value; win32::HWND handle; Point position; mut void* raw; }
    thread_local mut Payload* pending;
    thread_local mut Payload* registered;
    export fn mark_registered(mut Payload* owner) { registered = owner; }
    export fn retain(mut Payload* owner) { pending = owner; }
    export fn read() -> mut Payload* { return pending; }
    export fn address_of_pending() -> mut Payload mut** { return &pending; }
}
'''
tls_creation = creation_base.replace('class Payload { i32 value; }',
    'include <producer>; import <producer>;').replace('Payload', 'window_tls::Payload')
tls_allocation = '''    mut window_tls::Payload* owner = (mut window_tls::Payload*)clib::malloc(#sizeof(window_tls::Payload));
    if (owner == nullptr) { return 0; }
    new window_tls::Payload() @ (owner);
'''
tls_creation = tls_creation.replace(tls_allocation, '').replace('    wchar[2] name;', tls_allocation +
    '''    window_tls::retain(owner);
    if (window_tls::read() != owner) { mut i32* bad = nullptr; *bad = 1; }
    EXPOSE
    wchar[2] name;''').replace('BODY',creation_call).replace('if ((u16)atom == 0) { discard', 'if ((u16)atom == 0) { window_tls::retain(nullptr); discard')
handle_callback = '''-> win32::LRESULT {
    if ((u32)message == 0x81) {
        mut window_tls::Payload* owner=window_tls::read();
        if (owner == nullptr) { return 0; }
        HANDLE_STORE
        window_tls::mark_registered(owner);
        window_tls::Point position;
        position.x=1; position.y=2;
        owner->position = position;
    }
    return 1;
}'''
handle_creation = tls_creation.replace('EXPOSE','').replace('-> win32::LRESULT { return 1; }',handle_callback)
tls_cases = (
    ('creation-replay-private-tls-scoped-hwnd-store', handle_creation.replace('HANDLE_STORE','owner->handle=window;'),
        'native recurring callback changes a pointer or nonowner graph identity in post-NCCREATE success phase'),
    ('creation-replay-private-tls-forged-hwnd-store', handle_creation.replace('HANDLE_STORE','owner->handle=(win32::HWND)owner;'),
        'built-in member replacement requires a destroyed ordinary record in its exact current writable slot'),
    ('creation-replay-private-tls-pointer-store', handle_creation.replace('HANDLE_STORE','owner->raw=(mut void*)owner;'),
        'built-in member replacement requires a destroyed ordinary record in its exact current writable slot'),
    ('creation-replay-private-tls-owner', tls_creation.replace('EXPOSE',''),
        'complete creation and reentrant dispatch effects remain unmodeled'),
    ('creation-replay-private-tls-slot-exposed', tls_creation.replace('extern "system" fn procedure',
        'extern "C" abstract fn expose_pending(mut void* slot) { expose_pending(slot); }\nextern "system" fn procedure')
        .replace('EXPOSE','expose_pending((mut void*)window_tls::address_of_pending());'),
        'native creation context must retain one actual live independent placed object'),
    ('creation-replay-private-tls-owner-exposed', tls_creation.replace('extern "system" fn procedure',
        'extern "C" abstract fn expose_pending(mut void* slot) { expose_pending(slot); }\nextern "system" fn procedure')
        .replace('EXPOSE','expose_pending((mut void*)owner);'),
        'native creation context must retain one actual live independent placed object'),
    ('creation-replay-private-tls-owner-address-bits', tls_creation.replace('EXPOSE','usize bits=(usize)owner; discard bits;'),
        'native creation context must retain one actual live independent placed object'),
    ('creation-replay-private-tls-unknown-observation', tls_creation.replace('extern "system" fn procedure',
        'extern "C" abstract fn unknown_pointer() -> mut void* { return unknown_pointer(); }\nextern "C" abstract fn expose_pending(mut void* slot) { expose_pending(slot); }\nextern "system" fn procedure')
        .replace('EXPOSE','expose_pending(unknown_pointer());'),
        'native creation context must retain one actual live independent placed object'),
)
with tempfile.TemporaryDirectory(prefix='crucible-window-tls-') as directory:
    root = Path(directory)
    project = manifest.replace('  app:\n', '  producer:\n    type: static\n    entry: producer.cb\n  app:\n')
    (root / 'cinnabar.yaml').write_text(project, encoding='utf-8')
    for lib in ('windows', 'clib', 'runtime'):
        shutil.copytree(repo / 'libs' / lib, root / 'libs' / lib)
    (root / 'producer.cb').write_text('module producer { include "tls.cb"; import "tls.cb"; }', encoding='utf-8')
    (root / 'tls.cb').write_text(tls_source, encoding='utf-8')
    result = subprocess.run([compiler, '--batch', 'build', 'cinnabar.yaml', 'producer'], cwd=root,
                            capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result.stdout + result.stderr
    for name, body, expected in tls_cases:
        (root / 'app.cb').write_text(body, encoding='utf-8')
        result = subprocess.run([compiler, '--batch', 'build', 'cinnabar.yaml', 'app'], cwd=root,
                                capture_output=True, text=True, timeout=15)
        output = result.stdout + result.stderr
        print(name, 'exit', result.returncode, flush=True)
        assert result.returncode != 0 and expected in output, (name, output)
