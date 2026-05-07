#!/usr/bin/env python3
"""
pyexec — Execute a binary that is readable but not executable.

Reads the binary into an anonymous in-memory file (memfd_create),
then executes it via /proc/self/fd/N, bypassing filesystem execute
permission checks. Remaining arguments are forwarded to the binary.

Usage:
    pyexec.py <binary> [args ...]
"""

import ctypes
import ctypes.util
import os
import sys

MFD_CLOEXEC = 0x0001


def memfd_create(name: str, flags: int = 0) -> int:
    """Create an anonymous file via memfd_create(2) and return its fd."""
    libc = ctypes.CDLL(ctypes.util.find_library("c"), use_errno=True)
    libc.memfd_create.argtypes = [ctypes.c_char_p, ctypes.c_uint]
    libc.memfd_create.restype = ctypes.c_int
    fd = libc.memfd_create(name.encode(), flags)
    if fd < 0:
        errno = ctypes.get_errno()
        raise OSError(errno, os.strerror(errno))
    return fd


def main() -> None:
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <binary> [args ...]", file=sys.stderr)
        sys.exit(1)

    binary_path = sys.argv[1]
    argv = sys.argv[1:]  # argv[0] = binary name, rest = its arguments

    # Read the binary (only needs read permission, not execute)
    with open(binary_path, "rb") as f:
        data = f.read()

    # Create an anonymous in-memory file and write the binary into it
    fd = memfd_create("pyexec", MFD_CLOEXEC)
    os.write(fd, data)

    # Execute via /proc/self/fd/N — the memfd has no noexec restriction
    fd_path = f"/proc/self/fd/{fd}"
    os.execve(fd_path, argv, os.environ)


if __name__ == "__main__":
    main()
