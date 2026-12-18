from __future__ import annotations

import errno
import os

import pytest

from services.manufacturing.nofollow import open_nofollow


def test_regular_file_opens_as_bytes(tmp_path):
    target = tmp_path / "job.xml"
    target.write_bytes(b"a\r\nb\x1a c")
    fd = open_nofollow(target)
    try:
        assert os.read(fd, 64) == b"a\r\nb\x1a c"
        assert not os.get_inheritable(fd)
    finally:
        os.close(fd)


def test_symlink_is_refused(tmp_path):
    target = tmp_path / "real.xml"
    target.write_bytes(b"<job/>")
    link = tmp_path / "link.xml"
    link.symlink_to(target)
    with pytest.raises(OSError) as refused:
        open_nofollow(link)
    assert refused.value.errno == errno.ELOOP


@pytest.mark.skipif(hasattr(os, "O_NOFOLLOW"), reason="the open call itself refuses links here")
def test_name_that_no_longer_refers_to_the_opened_file_is_refused(tmp_path, monkeypatch):
    target = tmp_path / "real.xml"
    target.write_bytes(b"<job/>")
    other = tmp_path / "other.xml"
    other.write_bytes(b"<other/>")
    swapped = os.lstat(other)
    monkeypatch.setattr(os, "lstat", lambda path: swapped)
    with pytest.raises(OSError) as refused:
        open_nofollow(target)
    assert refused.value.errno == errno.ELOOP
    monkeypatch.undo()
    target.unlink()  # the refused descriptor was closed, or Windows would not delete the file
