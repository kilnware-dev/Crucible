import io
import _winapi

class OverlappedPipe(io.RawIOBase):
    def __init__(self, path):
        super().__init__()
        self.handle = _winapi.CreateFile(path, _winapi.GENERIC_READ | _winapi.GENERIC_WRITE, 0, _winapi.NULL, _winapi.OPEN_EXISTING, _winapi.FILE_FLAG_OVERLAPPED, _winapi.NULL)
    def readable(self): return True
    def writable(self): return True
    @staticmethod
    def finish(operation, error):
        timed_out = False
        if error == _winapi.ERROR_IO_PENDING:
            if _winapi.WaitForMultipleObjects([operation.event], False, 30000) != _winapi.WAIT_OBJECT_0:
                timed_out = True
                operation.cancel()
        count, error = operation.GetOverlappedResult(True)
        if timed_out and error == _winapi.ERROR_OPERATION_ABORTED:
            raise TimeoutError('named pipe I/O exceeded 30 seconds')
        if error: raise OSError(0, 'named pipe I/O failed', None, error)
        return count
    def readinto(self, buffer):
        if not len(buffer): return 0
        try:
            operation, error = _winapi.ReadFile(self.handle, len(buffer), overlapped=True)
            count = self.finish(operation, error)
            buffer[:count] = operation.getbuffer()[:count]
            return count
        except OSError as error:
            if getattr(error, 'winerror', None) in (109, 232, 233): return 0
            raise
    def write(self, buffer):
        if not len(buffer): return 0
        operation, error = _winapi.WriteFile(self.handle, buffer, overlapped=True)
        return self.finish(operation, error)
    def close(self):
        handle = getattr(self, 'handle', None)
        if handle is not None:
            self.handle = None
            _winapi.CloseHandle(handle)
        super().close()
