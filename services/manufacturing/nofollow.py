"""Open a file for reading without following a symlink at its last component."""
from __future__ import annotations

import errno
import os
import stat


def open_nofollow(path: str | os.PathLike[str]) -> int:
    """Open *path* read-only as bytes. A symlink there raises ``OSError`` with ``ELOOP``.

    POSIX refuses the link in the open call. Windows has no flag for that, so the file
    that was opened is compared with what the name refers to: a link, or a name swapped
    for one while it was being opened, is refused the same way.
    """
    if hasattr(os, "O_NOFOLLOW"):
        return os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    fd = os.open(path, os.O_RDONLY | os.O_BINARY | os.O_NOINHERIT)
    try:
        named = os.lstat(path)
        if stat.S_ISLNK(named.st_mode) or not os.path.samestat(named, os.fstat(fd)):
            raise OSError(errno.ELOOP, os.strerror(errno.ELOOP), os.fspath(path))
    except BaseException:
        os.close(fd)
        raise
    return fd
