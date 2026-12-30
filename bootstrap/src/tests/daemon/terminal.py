"""Exercise the actual full-screen UI inside a native pseudo-terminal."""
import os
import pathlib
import subprocess
import sys
import tempfile
import threading
import time

exe = pathlib.Path(sys.argv[1]).resolve()
os.environ.pop("NO_COLOR", None)

class TerminalSession:
    def __init__(self, command, cwd):
        self.output = bytearray()
        self.lock = threading.Lock()
        self.reader = None
        if os.name == "nt":
            self._windows(command, cwd)
        else:
            import fcntl
            import pty
            import struct
            import termios
            self.master, slave = pty.openpty()
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 32, 110, 0, 0))
            env = dict(os.environ, TERM="xterm-256color")
            env.pop("NO_COLOR", None)
            self.process = subprocess.Popen(command, cwd=cwd, stdin=slave, stdout=slave,
                                            stderr=slave, env=env)
            os.close(slave)
        self.reader = threading.Thread(target=self._drain, daemon=True)
        self.reader.start()

    def _windows(self, command, cwd):
        import ctypes as c
        from ctypes import wintypes as w
        k = c.WinDLL("kernel32", use_last_error=True)
        self.k, self.c, self.w = k, c, w

        class COORD(c.Structure):
            _fields_ = [("X", c.c_short), ("Y", c.c_short)]

        class STARTUPINFO(c.Structure):
            _fields_ = [("cb", w.DWORD), ("lpReserved", w.LPWSTR),
                        ("lpDesktop", w.LPWSTR), ("lpTitle", w.LPWSTR),
                        ("dwX", w.DWORD), ("dwY", w.DWORD), ("dwXSize", w.DWORD),
                        ("dwYSize", w.DWORD), ("dwXCountChars", w.DWORD),
                        ("dwYCountChars", w.DWORD), ("dwFillAttribute", w.DWORD),
                        ("dwFlags", w.DWORD), ("wShowWindow", w.WORD),
                        ("cbReserved2", w.WORD), ("lpReserved2", c.c_void_p),
                        ("hStdInput", w.HANDLE), ("hStdOutput", w.HANDLE),
                        ("hStdError", w.HANDLE)]

        class STARTUPINFOEX(c.Structure):
            _fields_ = [("StartupInfo", STARTUPINFO), ("lpAttributeList", c.c_void_p)]

        class PROCESS_INFORMATION(c.Structure):
            _fields_ = [("hProcess", w.HANDLE), ("hThread", w.HANDLE),
                        ("dwProcessId", w.DWORD), ("dwThreadId", w.DWORD)]

        k.CreatePipe.argtypes = [c.POINTER(w.HANDLE), c.POINTER(w.HANDLE), c.c_void_p, w.DWORD]
        k.CloseHandle.argtypes = [w.HANDLE]
        k.CreatePseudoConsole.argtypes = [COORD, w.HANDLE, w.HANDLE, w.DWORD, c.POINTER(w.HANDLE)]
        k.CreatePseudoConsole.restype = c.c_long
        k.ClosePseudoConsole.argtypes = [w.HANDLE]
        k.ResizePseudoConsole.argtypes = [w.HANDLE, COORD]
        k.ResizePseudoConsole.restype = c.c_long
        self.COORD = COORD
        k.InitializeProcThreadAttributeList.argtypes = [c.c_void_p, w.DWORD, w.DWORD, c.POINTER(c.c_size_t)]
        k.UpdateProcThreadAttribute.argtypes = [c.c_void_p, w.DWORD, c.c_size_t, c.c_void_p,
                                                 c.c_size_t, c.c_void_p, c.c_void_p]
        k.DeleteProcThreadAttributeList.argtypes = [c.c_void_p]
        k.CreateProcessW.argtypes = [w.LPCWSTR, w.LPWSTR, c.c_void_p, c.c_void_p, w.BOOL,
                                    w.DWORD, c.c_void_p, w.LPCWSTR,
                                    c.POINTER(STARTUPINFOEX), c.POINTER(PROCESS_INFORMATION)]
        k.ReadFile.argtypes = [w.HANDLE, c.c_void_p, w.DWORD, c.POINTER(w.DWORD), c.c_void_p]
        k.WriteFile.argtypes = [w.HANDLE, c.c_void_p, w.DWORD, c.POINTER(w.DWORD), c.c_void_p]
        k.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]
        k.WaitForSingleObject.restype = w.DWORD
        k.GetExitCodeProcess.argtypes = [w.HANDLE, c.POINTER(w.DWORD)]
        k.TerminateProcess.argtypes = [w.HANDLE, w.UINT]

        def check(ok):
            if not ok:
                raise c.WinError(c.get_last_error())

        self.write_handle, self.read_handle = w.HANDLE(), w.HANDLE()
        ir, ow = w.HANDLE(), w.HANDLE()
        check(k.CreatePipe(c.byref(ir), c.byref(self.write_handle), None, 0))
        check(k.CreatePipe(c.byref(self.read_handle), c.byref(ow), None, 0))
        self.pty = w.HANDLE()
        result = k.CreatePseudoConsole(COORD(110, 32), ir, ow, 0, c.byref(self.pty))
        k.CloseHandle(ir)
        k.CloseHandle(ow)
        if result != 0:
            raise OSError(f"CreatePseudoConsole: {result:#x}")
        size = c.c_size_t()
        k.InitializeProcThreadAttributeList(None, 1, 0, c.byref(size))
        attributes = c.create_string_buffer(size.value)
        check(k.InitializeProcThreadAttributeList(attributes, 1, 0, c.byref(size)))
        try:
            check(k.UpdateProcThreadAttribute(attributes, 0, 0x00020016, self.pty,
                                                c.sizeof(w.HANDLE), None, None))
            startup = STARTUPINFOEX()
            startup.StartupInfo.cb = c.sizeof(startup)
            startup.lpAttributeList = c.cast(attributes, c.c_void_p)
            info = PROCESS_INFORMATION()
            # CTest redirects its own standard handles. Windows can pass
            # those inherited handles even to a process attached to ConPTY.
            # Bind the child's stdio to its actual attached console first.
            launcher = r"""
import ctypes as c
from ctypes import wintypes as w
import msvcrt, os, subprocess, sys
k = c.WinDLL("kernel32", use_last_error=True)
k.CreateFileW.argtypes = [w.LPCWSTR, w.DWORD, w.DWORD, c.c_void_p, w.DWORD, w.DWORD, w.HANDLE]
k.CreateFileW.restype = w.HANDLE
def console_file(name, mode):
    handle = k.CreateFileW(name, 0xc0000000, 3, None, 3, 0, None)
    if handle in (None, c.c_void_p(-1).value):
        raise c.WinError(c.get_last_error())
    descriptor = msvcrt.open_osfhandle(handle, os.O_RDONLY if mode == "rb" else os.O_WRONLY)
    return os.fdopen(descriptor, mode, buffering=0)
with console_file("CONIN$", "rb") as cin, console_file("CONOUT$", "wb") as cout:
    result = subprocess.run(sys.argv[1:], stdin=cin, stdout=cout, stderr=cout)
sys.exit(result.returncode)
"""
            line = c.create_unicode_buffer(subprocess.list2cmdline([sys.executable, "-c", launcher, *command]))
            check(k.CreateProcessW(None, line, None, None, False, 0x00080000, None, str(cwd),
                                     c.byref(startup), c.byref(info)))
            self.process = info.hProcess
            k.CloseHandle(info.hThread)
        finally:
            k.DeleteProcThreadAttributeList(attributes)

    def _drain(self):
        while True:
            if os.name == "nt":
                data = self.c.create_string_buffer(8192)
                count = self.w.DWORD()
                if not self.k.ReadFile(self.read_handle, data, len(data), self.c.byref(count), None) or not count.value:
                    return
                current = data.raw[:count.value]
            else:
                try:
                    current = os.read(self.master, 8192)
                except OSError:
                    return
                if not current:
                    return
            with self.lock:
                self.output.extend(current)

    def snapshot(self):
        with self.lock:
            return bytes(self.output)

    def wait_text(self, text, timeout=30, since=0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if text in self.snapshot()[since:]:
                return
            time.sleep(.025)
        raise AssertionError(f"Missing terminal content {text!r}; output tail: {self.snapshot()[-12000:]!r}")

    def resize(self, columns, rows):
        if os.name == "nt":
            result = self.k.ResizePseudoConsole(self.pty, self.COORD(columns, rows))
            assert result == 0, result
        else:
            import fcntl
            import struct
            import termios
            fcntl.ioctl(self.master, termios.TIOCSWINSZ, struct.pack("HHHH", rows, columns, 0, 0))

    def send(self, command):
        self.send_raw(command.encode("utf-8") + b"\r")

    def send_raw(self, data):
        if os.name == "nt":
            count = self.w.DWORD()
            if not self.k.WriteFile(self.write_handle, data, len(data), self.c.byref(count), None) or count.value != len(data):
                raise OSError("could not write terminal input")
        else:
            os.write(self.master, data)

    def finish(self, timeout=30):
        if os.name == "nt":
            if self.k.WaitForSingleObject(self.process, timeout * 1000) != 0:
                raise TimeoutError("interactive compiler did not exit")
            code = self.w.DWORD()
            self.k.GetExitCodeProcess(self.process, self.c.byref(code))
            return code.value
        return self.process.wait(timeout=timeout)

    def close(self):
        if os.name == "nt":
            if self.k.WaitForSingleObject(self.process, 0) != 0:
                self.k.TerminateProcess(self.process, 1)
                self.k.WaitForSingleObject(self.process, 10000)
            self.k.CloseHandle(self.write_handle)
            self.k.ClosePseudoConsole(self.pty)
            self.reader.join(timeout=3)
            self.k.CloseHandle(self.read_handle)
            self.k.CloseHandle(self.process)
        else:
            if self.process.poll() is None:
                self.process.terminate()
                self.process.wait(timeout=10)
            os.close(self.master)
            self.reader.join(timeout=3)



if "--probe" in sys.argv:
    with tempfile.TemporaryDirectory(prefix="crucible-terminal-probe-") as directory:
        terminal = TerminalSession([str(exe), "--crucible-terminal-probe"], pathlib.Path(directory))
        try:
            terminal.wait_text(b"TARGETS")
            for glyph in (("x", "+", "~", "o") if os.name == "nt" else ("\u00d7", "\u25cf", "\u25d0", "\u25cb")):
                terminal.wait_text(glyph.encode("utf-8"))
            terminal.wait_text(b"ordinary output")
            if os.name != "nt":
                import base64
                sequence = b"\x1b]52;c;" + base64.b64encode("error CAT1006: copy this Unicode diagnostic: ─‾\n".encode()) + b"\x07"
                assert sequence not in terminal.snapshot()
                terminal.send_raw(b"\x1b[99;6u")
                terminal.wait_text(sequence)
                terminal.wait_text(b"Clipboard requested")
            before = len(terminal.snapshot())
            terminal.resize(76, 24)
            terminal.wait_text("\u252c".encode("utf-8"), since=before)
            terminal.resize(110, 32)
            before = len(terminal.snapshot())
            terminal.send_raw(b"bui")
            terminal.wait_text(b"ld ", since=before)
            before = len(terminal.snapshot())
            terminal.send_raw(b"\t")
            terminal.wait_text(b"build ", since=before)
            before = len(terminal.snapshot())
            terminal.send_raw(b"\t")
            terminal.wait_text(b"build app", since=before)
            assert b"Accepted build app" not in terminal.snapshot()
            terminal.send_raw(b"\r")
            terminal.wait_text(b"Accepted build app")
            terminal.wait_text(b"LOG TAIL SENTINEL")
            before = len(terminal.snapshot())
            terminal.send_raw(b"run ")
            terminal.wait_text(b"app", since=before)
            terminal.send_raw(b"\x1bOR")
            terminal.wait_text(b"[LOG SCROLL]")
            before = len(terminal.snapshot())
            terminal.send_raw(b"\x1b[H")
            terminal.wait_text(b"error CAT1006", since=before)
            before = len(terminal.snapshot())
            terminal.send_raw(b"\x1b[6~")
            terminal.wait_text(b"Scrollable log record", since=before)
            if os.name != "nt":
                before = len(terminal.snapshot())
                terminal.send_raw(b"\x03")
                terminal.wait_text(b"\x07", since=before)
                import re, base64
                clip = re.findall(rb"\x1b\]52;c;([A-Za-z0-9+/=]+)\x07", terminal.snapshot()[before:])
                assert clip
                copied = base64.b64decode(clip[-1])
                assert b"Scrollable log record 0" in copied and b"LOG TAIL SENTINEL" in copied
            terminal.send_raw(b"\x1b[F")
            terminal.send_raw(b"\x1bOQ")
            terminal.send_raw(b"\x1b[C\r")
            terminal.wait_text(b"Accepted run app")
            terminal.wait_text(b"Check 1.23s")
            terminal.wait_text(b"P 1 F 0 R 1 Left 3")
            terminal.send("progress")
            terminal.wait_text(b"Tests failed")
            terminal.wait_text(b"P 3 F 1 R 1 Left 0")
            terminal.wait_text(b"FAIL invariant")
            terminal.send_raw(b"\x1bOR\t")
            terminal.wait_text(b"[DIAGNOSTICS SCROLL]")
            before = len(terminal.snapshot())
            terminal.send_raw(b"\x1b[F")
            terminal.wait_text(b"DIAGNOSTIC TAIL SENTINEL", since=before)
            if os.name != "nt":
                before = len(terminal.snapshot())
                terminal.send_raw(b"\x03")
                terminal.wait_text(b"Clipboard requested", since=before)
                clip = re.findall(rb"\x1b\]52;c;([A-Za-z0-9+/=]+)\x07", terminal.snapshot()[before:])
                assert clip
                copied = base64.b64decode(clip[-1])
                assert b"FAIL invariant" in copied and b"DIAGNOSTIC TAIL SENTINEL" in copied
            terminal.send_raw(b"\x1bOQ")
            before_clear = len(terminal.snapshot())
            terminal.send("clear")
            terminal.wait_text(b"No diagnostics", since=before_clear)
            terminal.send("exit")
            assert terminal.finish() == 0
            if os.name != "nt":
                output = terminal.snapshot()
                assert b"\x1b[2;90mld " in output
                for style, glyph in ((31, "×"), (32, "●"), (36, "◐"), (33, "○")):
                    assert f"\x1b[{style}m{glyph}\x1b[0m".encode("utf-8") in output
                assert b"\x1b[31merror CAT1006" in output
                assert b"\x1b[31m" + "‾‾‾‾‾‾‾‾".encode("utf-8") in output or b"\x1b[31m " + "‾‾‾‾‾‾‾‾".encode("utf-8") in output
                assert b"\x1b[0mabcdefghijklmnopqrstuvwxyz" in output
                assert b"\x1b[31mordinary output" not in output
                import re
                plain = re.sub(rb"\x1b\[[0-9;?]*[A-Za-z]", b"", output)
                assert "├─────╮".encode() in plain
                assert "│ ordinary output ".encode() in plain
        finally:
            terminal.close()
    print("PASS native terminal input, completion, resize and palette without daemon dependency")
    sys.exit(0)


if "--test-log" not in sys.argv:
    with tempfile.TemporaryDirectory(prefix="crucible-terminal-") as directory:
        root = pathlib.Path(directory)
        (root / "cinnabar.yaml").write_text(
            'version: "2026.12"\nproject:\n  name: TerminalTest\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n')
        (root / "main.cb").write_text('fn main(i32 argc, char** argv) -> i32 { return 7; }')
        terminal = TerminalSession([str(exe), "--editor", str(root / "cinnabar.yaml")], root)
        try:
            terminal.wait_text(b"WORKSPACE")
            terminal.wait_text(b"TerminalTest")
            terminal.wait_text(b"TARGETS")
            for glyph in ("\u256d", "\u252c", "\u2534", "\u256f"):
                terminal.wait_text(glyph.encode("utf-8"))
            # Resize with no command input: the terminal must repaint itself.
            before_resize = len(terminal.snapshot())
            terminal.resize(76, 24)
            terminal.wait_text("\u252c".encode("utf-8"), since=before_resize)
            terminal.resize(110, 32)
            terminal.send("view help")
            terminal.wait_text(b"Workspace commands")
            terminal.send("view log")
            terminal.send_raw(b"help wrong\x17run\r")
            terminal.wait_text(b"Launch an existing artifact")
            terminal.send("view workspace")
            artifact = root / ".build" / "debug" / ("app.exe" if os.name == "nt" else "app")
            before_completion = len(terminal.snapshot())
            terminal.send_raw(b"bui")
            terminal.wait_text(b"ld ", since=before_completion)
            before_accept = len(terminal.snapshot())
            terminal.send_raw(b"\t")
            terminal.wait_text(b"build ", since=before_accept)
            before_target = len(terminal.snapshot())
            terminal.send_raw(b"\t")
            terminal.wait_text(b"build app", since=before_target)
            assert not artifact.exists(), "completion must never execute commands"
            terminal.send_raw(b"\r")
            terminal.wait_text(b"Ready app")
            assert artifact.is_file()
            terminal.send("run --inline app")
            terminal.wait_text(b"Process exited with code 7")
            (root / "main.cb").write_text(
                "fn main(i32 argc, char** argv) -> i32 { " + " " * 85 + "return +; }")
            before_error = len(terminal.snapshot())
            terminal.send("build app")
            terminal.wait_text(b"error CAT", since=before_error)
            terminal.wait_text("\u203e".encode("utf-8"), since=before_error)
            terminal.send("exit")
            assert terminal.finish() == 0
            assert b"crucible> " not in terminal.snapshot(), "line-mode prompt leaked into interactive terminal"
        finally:
            terminal.close()
    print("PASS native full-screen terminal, view switching, contextual help, build progress and inline run")

# Explicit test execution is a renderer operation, not a transient console
# handoff. A warm static check does not alter the published artifact, and
# test output and its final status stay in the existing terminal log. This
# focused fixture needs no LSP socket (use --test-log in restricted CI).
with tempfile.TemporaryDirectory(prefix="crucible-terminal-test-log-") as directory:
    root = pathlib.Path(directory)
    # This fixture deliberately exercises raw native stdout, not foreign proofs.
    (root / "cinnabar.yaml").write_text(
        'version: "2026.12"\nprofiles:\n  debug:\n    optimization: O0\n    tests: true\n    proofs: false\n'
        'targets:\n  app:\n    type: executable\n    entry: main.cb\n')
    (root / "main.cb").write_text(
        'extern "C" fn puts(char* text) -> discard i32;\n'
        '#["test"] fn sample() { puts("captured sample output"); }\n'
        'fn main(i32 argc, char** argv) -> i32 { return 7; }')
    artifact = root / ".build/debug" / ("app.exe" if os.name == "nt" else "app")
    terminal = TerminalSession([str(exe), "--no-lsp", str(root / "cinnabar.yaml")], root)
    try:
        terminal.wait_text(b"Build succeeded")
        assert artifact.is_file()
        baseline = artifact.read_bytes()
        before_check = len(terminal.snapshot())
        terminal.send("check app")
        terminal.wait_text(b"Check succeeded", since=before_check)
        assert artifact.read_bytes() == baseline
        checked = terminal.snapshot()[before_check:]
        assert b"PASS sample" not in checked and b"Process exited with code" not in checked
        before_test = len(terminal.snapshot())
        terminal.send("test app")
        terminal.wait_text(b"captured sample output", since=before_test)
        terminal.wait_text(b"PASS sample", since=before_test)
        terminal.wait_text(b"Test passed", since=before_test)
        assert artifact.is_file()
        # The renderer must never leave the alternate screen during a test,
        # even though its child wrote output through a separate native pipe.
        tested = terminal.snapshot()[before_test:]
        assert b"\x1b[?1049l" not in tested, tested[-6000:]
        if os.name != "nt":
            assert b"\x1b[?1049h" not in tested, tested[-6000:]
        terminal.send("exit")
        assert terminal.finish() == 0
        if os.name != "nt":
            terminal.wait_text(b"\x1b[?1049l", since=before_test)
    finally:
        terminal.close()
print("PASS static check preserves artifact; native test output remains in the existing terminal")
