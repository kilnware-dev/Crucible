"""Native ELF TLS destruction keeps the owning shared library alive."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory(prefix="crucible-tls-dso-") as directory:
    root = pathlib.Path(directory)
    (root / "cinnabar.yaml").write_text('''version: "2026.12"
project:
  name: TlsDso
default_target: app
targets:
  tls_test:
    type: shared
    entry: library.cb
  app:
    entry: app.cb
''')
    (root / "library.cb").write_text('''
extern "C" fn puts(char* text) -> discard i32;

class trace {
    char* label;
    fn trace(char* label) : this.label = label {}
    fn ~trace() { puts(this.label); }
}

thread_local trace global("global");

export extern "C" fn touch() {
    puts(global.label);
    thread_local shared trace first("first");
    thread_local shared trace second("second");
}
''')
    (root / "app.cb").write_text('''
extern "C" fn puts(char* text) -> discard i32;
extern "C" fn dlopen(char* path, i32 mode) -> mut void*;
extern "C" fn dlsym(mut void* library, char* symbol) -> mut void*;
extern "C" fn dlclose(mut void* library) -> i32;
extern "C" fn pthread_create(mut usize* thread, void* attributes,
    (extern "C" fn(mut void*) -> mut void*)* start, mut void* parameter) -> i32;
extern "C" fn pthread_join(usize thread, void mut** result) -> i32;

using touch_fn = (extern "C" fn() -> void)*;

extern "C" fn worker(mut void* failure) -> mut void* {
    mut void* library = dlopen("./.build/debug/tls_test.so", 2);
    if (library == nullptr) { return failure; }
    touch_fn touch = (touch_fn)dlsym(library, "touch");
    if (touch == nullptr) { return failure; }
    touch();
    touch();
    if (dlclose(library) != 0) { return failure; }
    puts("worker closed library");
    return nullptr;
}

fn main(i32 argc, char** argv) -> i32 {
    mut usize thread;
    mut i32 failure;
    if (pthread_create(&thread, nullptr, &worker, &failure) != 0) { return 1; }
    mut void* result;
    if (pthread_join(thread, &result) != 0 || result != nullptr) { return 2; }
    puts("joined");
    return 0;
}
''')
    for target in ("tls_test", "app"):
        build = subprocess.run(
            [str(compiler), "--batch", "build", "cinnabar.yaml", target],
            cwd=root, capture_output=True, text=True, timeout=60,
        )
        assert build.returncode == 0, (build.stdout, build.stderr)

    result = subprocess.run(
        [str(root / ".build/debug/app")], cwd=root,
        capture_output=True, text=True, timeout=20,
    )
    expected = "global\nglobal\nworker closed library\nsecond\nfirst\nglobal\njoined\n"
    assert result.returncode == 0 and result.stdout == expected, (
        result.returncode, result.stdout, result.stderr,
    )
    print("PASS TLS destructors retain their DSO after dlclose and execute once in reverse order")
