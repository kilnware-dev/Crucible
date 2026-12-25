"""Non-interactive subprocess execution for the bootstrap and regression tests."""
import os
import signal
import subprocess
import threading


_spawn_lock = threading.Lock()


if os.name == "nt":
    import ctypes
    from ctypes import wintypes as w

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)

    def api(name, result, *args):
        function = getattr(kernel, name)
        function.restype = result
        function.argtypes = args
        return function

    set_error_mode = api("SetErrorMode", w.UINT, w.UINT)
    get_error_mode = api("GetErrorMode", w.UINT)
    # Inherited by child processes, including generated executables. CRT
    # report settings themselves are per-process and configured in Crucible.
    set_error_mode(get_error_mode() | 0x0001 | 0x0002 | 0x8000)

    class BasicLimit(ctypes.Structure):
        _fields_ = [
            ("PerProcessUserTimeLimit", ctypes.c_longlong),
            ("PerJobUserTimeLimit", ctypes.c_longlong),
            ("LimitFlags", w.DWORD),
            ("MinimumWorkingSetSize", ctypes.c_size_t),
            ("MaximumWorkingSetSize", ctypes.c_size_t),
            ("ActiveProcessLimit", w.DWORD),
            ("Affinity", ctypes.c_size_t),
            ("PriorityClass", w.DWORD),
            ("SchedulingClass", w.DWORD),
        ]

    class IoCounters(ctypes.Structure):
        _fields_ = [(name, ctypes.c_ulonglong) for name in (
            "ReadOperationCount", "WriteOperationCount", "OtherOperationCount",
            "ReadTransferCount", "WriteTransferCount", "OtherTransferCount")]

    class ExtendedLimit(ctypes.Structure):
        _fields_ = [
            ("BasicLimitInformation", BasicLimit),
            ("IoInfo", IoCounters),
            ("ProcessMemoryLimit", ctypes.c_size_t),
            ("JobMemoryLimit", ctypes.c_size_t),
            ("PeakProcessMemoryUsed", ctypes.c_size_t),
            ("PeakJobMemoryUsed", ctypes.c_size_t),
        ]

    class ThreadEntry(ctypes.Structure):
        _fields_ = [(name, kind) for name, kind in (
            ("dwSize", w.DWORD), ("cntUsage", w.DWORD),
            ("th32ThreadID", w.DWORD), ("th32OwnerProcessID", w.DWORD),
            ("tpBasePri", w.LONG), ("tpDeltaPri", w.LONG), ("dwFlags", w.DWORD))]

    close_handle = api("CloseHandle", w.BOOL, w.HANDLE)
    create_job = api("CreateJobObjectW", w.HANDLE, w.LPVOID, w.LPCWSTR)
    set_job = api("SetInformationJobObject", w.BOOL, w.HANDLE, ctypes.c_int, w.LPVOID, w.DWORD)
    assign_job = api("AssignProcessToJobObject", w.BOOL, w.HANDLE, w.HANDLE)
    open_process = api("OpenProcess", w.HANDLE, w.DWORD, w.BOOL, w.DWORD)
    snapshot_threads = api("CreateToolhelp32Snapshot", w.HANDLE, w.DWORD, w.DWORD)
    first_thread = api("Thread32First", w.BOOL, w.HANDLE, ctypes.POINTER(ThreadEntry))
    next_thread = api("Thread32Next", w.BOOL, w.HANDLE, ctypes.POINTER(ThreadEntry))
    open_thread = api("OpenThread", w.HANDLE, w.DWORD, w.BOOL, w.DWORD)
    resume_thread = api("ResumeThread", w.DWORD, w.HANDLE)

    def new_job():
        job = create_job(None, None)
        if not job:
            raise ctypes.WinError(ctypes.get_last_error())
        limits = ExtendedLimit()
        limits.BasicLimitInformation.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if not set_job(job, 9, ctypes.byref(limits), ctypes.sizeof(limits)):
            error = ctypes.WinError(ctypes.get_last_error())
            close_handle(job)
            raise error
        return job

    def assign_and_resume(job, pid):
        # The child is suspended until it is in the job, so even a rapidly
        # spawned grandchild cannot escape cleanup. Popen closes the primary
        # thread handle, so find that thread using the documented Toolhelp API.
        process = open_process(0x0100 | 0x0001, False, pid)  # SET_QUOTA | TERMINATE
        if not process:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            if not assign_job(job, process):
                raise ctypes.WinError(ctypes.get_last_error())
        finally:
            close_handle(process)
        snapshot = snapshot_threads(0x00000004, 0)  # TH32CS_SNAPTHREAD
        if snapshot == ctypes.c_void_p(-1).value:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            entry = ThreadEntry()
            entry.dwSize = ctypes.sizeof(entry)
            found = first_thread(snapshot, ctypes.byref(entry))
            while found:
                if entry.th32OwnerProcessID == pid:
                    thread = open_thread(0x0002, False, entry.th32ThreadID)  # SUSPEND_RESUME
                    if not thread:
                        raise ctypes.WinError(ctypes.get_last_error())
                    try:
                        previous = resume_thread(thread)
                        if previous == 0xFFFFFFFF:
                            raise ctypes.WinError(ctypes.get_last_error())
                        if previous != 1:
                            raise OSError(f"unexpected suspend count {previous} for process {pid}")
                    finally:
                        close_handle(thread)
                    return
                entry.dwSize = ctypes.sizeof(entry)
                found = next_thread(snapshot, ctypes.byref(entry))
            raise OSError(f"could not locate suspended thread for process {pid}")
        finally:
            close_handle(snapshot)


class Process(subprocess.Popen):
    """Own the whole process tree, even if the original child crashes first."""

    def __init__(self, command, **kwargs):
        self.job = None
        self.tree_closed = False
        if os.name == "nt":
            env = dict(os.environ if kwargs.get("env") is None else kwargs["env"])
            env["CRUCIBLE_NONINTERACTIVE_TESTS"] = "1"
            kwargs["env"] = env
            kwargs["creationflags"] = kwargs.get("creationflags", 0) | 0x00000004  # CREATE_SUSPENDED
            self.job = new_job()
        else:
            kwargs["start_new_session"] = True
        try:
            if os.name == "nt":
                # Popen temporarily makes redirected handles inheritable. Do not
                # overlap that window with another runner's process creation.
                with _spawn_lock:
                    super().__init__(command, **kwargs)
            else:
                super().__init__(command, **kwargs)
            if self.job is not None:
                assign_and_resume(self.job, self.pid)
        except BaseException:
            if self.job is not None:
                close_handle(self.job)
                self.job = None
            if getattr(self, "pid", None) is not None:
                # Assignment itself may have failed; kill the suspended
                # process directly rather than leaving it behind.
                try:
                    self.kill()
                except ProcessLookupError:
                    pass
                self.wait()
                for stream in (self.stdin, self.stdout, self.stderr):
                    if stream is not None:
                        stream.close()
            raise

    def close_tree(self):
        if not self.tree_closed:
            self.tree_closed = True
            if os.name == "nt":
                if self.job is not None:
                    close_handle(self.job)
                    self.job = None
            else:
                try:
                    os.killpg(self.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
        self.wait(timeout=5)

    def __exit__(self, *exc):
        try:
            self.close_tree()
        finally:
            for stream in (self.stdin, self.stdout, self.stderr):
                if stream is not None:
                    try:
                        stream.close()
                    except BrokenPipeError:
                        pass


def exit_description(code):
    if code is None:
        return "still running"
    if os.name == "nt" and not 0 <= code <= 255:
        return f"{code} (0x{code & 0xFFFFFFFF:08X})"
    if os.name != "nt" and code < 0:
        try:
            return f"{code} ({signal.Signals(-code).name})"
        except ValueError:
            pass
    return str(code)


def run_process(command, *, cwd=None, input=None, capture_output=True, text=False, timeout=30, env=None):
    """Capture both streams and keep the real exit status, including crashes."""
    if not capture_output:
        raise ValueError("test subprocesses must capture their output")
    encoding = {"encoding": "utf-8", "errors": "replace"} if text else {}
    with Process(command, cwd=cwd, env=env, stdin=subprocess.DEVNULL if input is None else subprocess.PIPE,
                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=text, **encoding) as process:
        try:
            stdout, stderr = process.communicate(input, timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            original_exit = process.poll()
            process.close_tree()
            stdout, stderr = process.communicate(timeout=5)
            raise RuntimeError(f"timed out after {timeout}s: {command!r}; "
                               f"exit before cleanup: {exit_description(original_exit)}\n"
                               f"stdout:\n{stdout!r}\nstderr:\n{stderr!r}") from exc
        return subprocess.CompletedProcess(command, process.returncode, stdout, stderr)
