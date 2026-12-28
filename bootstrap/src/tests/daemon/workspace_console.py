"""Windows-only compiler workspace startup console tests; no IDE or user workspace."""
import ctypes
from ctypes import wintypes
from contextlib import contextmanager
import pathlib
import subprocess
import sys
import tempfile
import time
import uuid

assert sys.platform == "win32"
exe = str(pathlib.Path(sys.argv[1]).resolve())
helper_only = "--helper-only" in sys.argv[2:]
kernel = ctypes.WinDLL("kernel32", use_last_error=True)

def api(name, result, *arguments):
    function = getattr(kernel, name)
    function.restype = result
    function.argtypes = arguments
    return function

create_event = api("CreateEventW", wintypes.HANDLE, ctypes.c_void_p, wintypes.BOOL,
                   wintypes.BOOL, wintypes.LPCWSTR)
close = api("CloseHandle", wintypes.BOOL, wintypes.HANDLE)
wait = api("WaitForSingleObject", wintypes.DWORD, wintypes.HANDLE, wintypes.DWORD)
attach = api("AttachConsole", wintypes.BOOL, wintypes.DWORD)
free_console = api("FreeConsole", wintypes.BOOL)
open_file = api("CreateFileW", wintypes.HANDLE, wintypes.LPCWSTR, wintypes.DWORD,
                wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
INVALID_HANDLE = ctypes.c_void_p(-1).value

class KeyChar(ctypes.Union):
    _fields_ = [("UnicodeChar", wintypes.WCHAR), ("AsciiChar", ctypes.c_char)]

class KeyEvent(ctypes.Structure):
    _fields_ = [("bKeyDown", wintypes.BOOL), ("wRepeatCount", wintypes.WORD),
                ("wVirtualKeyCode", wintypes.WORD), ("wVirtualScanCode", wintypes.WORD),
                ("uChar", KeyChar), ("dwControlKeyState", wintypes.DWORD)]

class Event(ctypes.Union):
    _fields_ = [("key", KeyEvent), ("reserved", ctypes.c_byte * 16)]

class Record(ctypes.Structure):
    _fields_ = [("kind", wintypes.WORD), ("event", Event)]

class Coord(ctypes.Structure):
    _fields_ = [("x", ctypes.c_short), ("y", ctypes.c_short)]

class Rect(ctypes.Structure):
    _fields_ = [("left", ctypes.c_short), ("top", ctypes.c_short),
                ("right", ctypes.c_short), ("bottom", ctypes.c_short)]

class ScreenInfo(ctypes.Structure):
    _fields_ = [("size", Coord), ("cursor", Coord), ("attributes", wintypes.WORD),
                ("window", Rect), ("maximum", Coord)]

write_input = api("WriteConsoleInputW", wintypes.BOOL, wintypes.HANDLE, ctypes.POINTER(Record),
                  wintypes.DWORD, ctypes.POINTER(wintypes.DWORD))
screen_info = api("GetConsoleScreenBufferInfo", wintypes.BOOL, wintypes.HANDLE, ctypes.POINTER(ScreenInfo))
read_text = api("ReadConsoleOutputCharacterW", wintypes.BOOL, wintypes.HANDLE, wintypes.LPWSTR,
                wintypes.DWORD, Coord, ctypes.POINTER(wintypes.DWORD))

@contextmanager
def failure_event():
    token = uuid.uuid4().hex
    ctypes.set_last_error(0)
    handle = create_event(None, True, False, "Local\\Crucible.StartupFailed." + token)
    assert handle and ctypes.get_last_error() != 183
    try:
        yield token, handle
    finally:
        close(handle)

@contextmanager
def child_process(arguments, **settings):
    child = subprocess.Popen(arguments, **settings)
    try:
        yield child
    finally:
        if child.poll() is None:
            child.kill()
            child.wait(timeout=10)

def command(token, manifest):
    return [exe, "--workspace-console", token, str(manifest)]

def console_input(child, text, observe_failure=False):
    # Attach only to the uniquely launched test child's console. Never send
    # keystrokes to a foreground app or an unrelated user console.
    free_console()
    try:
        deadline = time.monotonic() + 3
        while not attach(child.pid):
            assert child.poll() is None and time.monotonic() < deadline, ctypes.WinError(ctypes.get_last_error())
            time.sleep(0.05)
        handle = open_file("CONIN$", 0xC0000000, 3, None, 3, 0, None)
        assert handle not in (None, INVALID_HANDLE)
        try:
            if observe_failure:
                output = open_file("CONOUT$", 0x80000000, 3, None, 3, 0, None)
                assert output not in (None, INVALID_HANDLE)
                try:
                    deadline = time.monotonic() + 3
                    while True:
                        info = ScreenInfo()
                        assert screen_info(output, ctypes.byref(info))
                        top = max(0, info.cursor.y - 12)
                        count = (info.cursor.y - top + 1) * info.size.x
                        buffer = ctypes.create_unicode_buffer(count + 1)
                        read = wintypes.DWORD()
                        assert read_text(output, buffer, count, Coord(0, top), ctypes.byref(read))
                        visible = buffer[:read.value]
                        if "Press any key" in visible:
                            break
                        assert time.monotonic() < deadline, visible
                        time.sleep(0.05)
                    assert "Crucible manifest:" in visible, visible
                finally:
                    close(output)
            records = (Record * len(text))()
            for record, ch in zip(records, text):
                record.kind = 1  # KEY_EVENT
                record.event.key.bKeyDown = True
                record.event.key.wRepeatCount = 1
                record.event.key.wVirtualKeyCode = 13 if ch == "\r" else ord(ch.upper())
                record.event.key.uChar.UnicodeChar = ch
            written = wintypes.DWORD()
            assert write_input(handle, records, len(records), ctypes.byref(written))
            assert written.value == len(records)
        finally:
            close(handle)
    finally:
        free_console()
        attach(0xFFFFFFFF)  # restore parent console if one exists

if len(sys.argv) > 2 and sys.argv[2] == "--inherited-probe":
    # This helper owns a fresh console. Crucible launched here inherits it,
    # and must not pause because a separate process is attached.
    with failure_event() as (token, event):
        with child_process(command(token, sys.argv[3])) as child:
            assert wait(event, 5000) == 0
            assert child.wait(timeout=5) == 2
    sys.exit(0)

with tempfile.TemporaryDirectory(prefix="crucible-workspace-console-") as directory:
    root = pathlib.Path(directory)
    invalid = root / "bad.yaml"
    invalid.write_text("invalid yaml!\n", encoding="utf-8")
    valid = root / "cinnabar.yaml"
    valid.write_text('version: "2026.12"\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n',
                     encoding="utf-8")
    (root / "main.cb").write_text("fn main(i32 argc, char** argv) -> i32 { return 0; }", encoding="utf-8")
    # Old CLI behavior and invalid/missing launcher identity fail promptly.
    invalid_launches = [command("invalid", invalid), command(uuid.uuid4().hex, invalid)]
    if not helper_only:
        invalid_launches += [[exe, str(invalid)], [exe, "--batch", "check", str(invalid), "app"]]
    for args in invalid_launches:
        result = subprocess.run(args, capture_output=True, timeout=5)
        assert result.returncode == 2, (args, result.stderr)
        assert b"Press any key" not in result.stderr
    # Event must be signaled even if no console can be safely retained.
    for flags in (0, subprocess.CREATE_NEW_CONSOLE, subprocess.DETACHED_PROCESS):
        with failure_event() as (token, event):
            result = subprocess.run(command(token, invalid), capture_output=True, input=b"",
                                    creationflags=flags, timeout=5)
            assert result.returncode == 2, result.stderr
            assert wait(event, 0) == 0
            assert b"Crucible manifest:" in result.stderr
            assert b"Press any key" not in result.stderr
    # Actual new-console startup failure, event delivered before prompt wait.
    with failure_event() as (token, event):
        with child_process(command(token, invalid), creationflags=subprocess.CREATE_NEW_CONSOLE) as child:
            assert wait(event, 5000) == 0
            # Eligibility was captured before the event; attaching now cannot
            # change whether this genuinely dedicated console is retained.
            assert child.poll() is None
            console_input(child, "x", observe_failure=True)
            assert child.wait(timeout=5) == 2
    # A compiler inheriting its launcher's genuine console never pauses.
    with child_process([sys.executable, __file__, exe, "--inherited-probe", str(invalid)],
                       creationflags=subprocess.CREATE_NEW_CONSOLE) as helper:
        assert helper.wait(timeout=15) == 0
    # A valid dedicated console exits normally; startup failure stays unsignaled.
    with failure_event() as (token, event):
        with child_process(command(token, valid), cwd=root, creationflags=subprocess.CREATE_NEW_CONSOLE) as child:
            console_input(child, "exit\r")
            assert child.wait(timeout=20) == 0
            assert wait(event, 0) == 258
    if helper_only:
        # A nonzero outcome after the interactive boundary is not a startup
        # failure, even in the launcher mode.
        with failure_event() as (token, event):
            result = subprocess.run(command(token, root / "late.yaml"), capture_output=True, timeout=5)
            assert result.returncode == 2 and wait(event, 0) == 258
            assert b"Press any key" not in result.stderr
print("PASS " + ("actual Win32 helper (simulated startup outcomes)" if helper_only else "actual compiler startup") +
      ": event, failure retention, console ownership and prompt-free automation")
