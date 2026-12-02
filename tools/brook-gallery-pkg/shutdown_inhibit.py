"""Bindings for the kernel's process-group-bound shutdown hold."""
import ctypes
import errno
import os


class ShutdownInhibitors:
    def __init__(self):
        self.syscall = ctypes.CDLL(None, use_errno=True).syscall
        self.syscall.restype = ctypes.c_long

    def acquire(self, pid, reason):
        # Keep UTF-8 intact at the kernel record's 79-byte payload boundary.
        text = reason.encode()[:79].decode(errors="ignore").encode()
        token = self.syscall(0xB2D, 0, ctypes.c_ulong(pid), ctypes.c_char_p(text))
        if token < 0:
            code = ctypes.get_errno()
            raise OSError(code, os.strerror(code))
        return token

    def release(self, token):
        result = self.syscall(0xB2D, 1, ctypes.c_uint64(token))
        if result < 0:
            code = ctypes.get_errno()
            if code != errno.ENOENT:
                raise OSError(code, os.strerror(code))
