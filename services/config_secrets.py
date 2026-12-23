"""Credentials and account details inside config.json, encrypted at rest on Windows.

Only the file holds the encrypted form: ``loads`` and ``dumps`` stand in for the json calls
at each place that reads or writes config.json, and everything in memory stays plain. On
Windows a non-empty credential is stored as ``dpapi:v1:<base64>``, encrypted by DPAPI for the
current user; elsewhere it is stored as it is. When DPAPI refuses, it is stored as
``session:v1:<base64>``, which only this Windows sign-in can read: after signing out or a
restart it loads as empty. When that fails too, saving fails and the file stays as it was. core/util/config_secrets.cpp is the C++ twin: change a format or
the key list in both.
"""
from __future__ import annotations

import base64
import json
import logging
import os
from typing import Any

from services import file_lock

_PREFIX = "dpapi:v1:"
_SESSION_PREFIX = "session:v1:"
_SESSION_MAGIC = b"chudware-session"  # one block; anything else came from another sign-in
_KEYS = frozenset({
    "api_key", "legacy_api_key", "access_token", "refresh_token", "id_token",
    "developer_token", "client_secret", "password", "accesskey", "secretkey",
    "email", "display_name",  # whose sign-in it is
})
_KEY_MAP = "keys"  # top level only: provider name -> API key, or a list of them

_LOG = logging.getLogger("chudware.config")


def _dpapi(data: bytes, *, protect: bool) -> bytes | None:
    """DPAPI output for *data*, or None when Windows refuses (or this is not Windows)."""
    if os.name != "nt":
        return None
    import ctypes
    from ctypes import wintypes

    class Blob(ctypes.Structure):
        _fields_ = [("size", wintypes.DWORD), ("data", ctypes.POINTER(ctypes.c_char))]

    crypt32 = ctypes.WinDLL("crypt32", use_last_error=True)
    local_free = ctypes.WinDLL("kernel32", use_last_error=True).LocalFree
    local_free.argtypes, local_free.restype = [ctypes.c_void_p], ctypes.c_void_p
    call = crypt32.CryptProtectData if protect else crypt32.CryptUnprotectData
    call.argtypes = [ctypes.POINTER(Blob), ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
                     ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(Blob)]
    call.restype = wintypes.BOOL
    buffer = ctypes.create_string_buffer(data, len(data))
    source, result = Blob(len(data), buffer), Blob()
    ui_forbidden = 0x1
    if not call(ctypes.byref(source), None, None, None, None, ui_forbidden, ctypes.byref(result)):
        return None
    try:
        return ctypes.string_at(result.data, result.size)
    finally:
        local_free(result.data)


def _session(data: bytes, *, protect: bool) -> bytes | None:
    """*data* (whole 16-byte blocks) encrypted for every process of this Windows sign-in."""
    if os.name != "nt" or not data or len(data) % 16:
        return None
    import ctypes
    from ctypes import wintypes

    crypt32 = ctypes.WinDLL("crypt32", use_last_error=True)
    call = crypt32.CryptProtectMemory if protect else crypt32.CryptUnprotectMemory
    call.argtypes, call.restype = [ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD], wintypes.BOOL
    buffer = ctypes.create_string_buffer(data, len(data))
    same_logon = 0x2
    return buffer.raw if call(buffer, len(data), same_logon) else None


def encrypt(value: str) -> str:
    """*value* as it is stored: encrypted on Windows, unchanged elsewhere. Raises OSError
    when Windows cannot encrypt it."""
    if os.name != "nt" or value.startswith((_PREFIX, _SESSION_PREFIX)):
        return value
    data = value.encode("utf-8")
    blob = _dpapi(data, protect=True)
    if blob is not None:
        return _PREFIX + base64.b64encode(blob).decode("ascii")
    # The next start or save tries again.
    plain = _SESSION_MAGIC + len(data).to_bytes(4, "little") + data
    blob = _session(plain + bytes(-len(plain) % 16), protect=True)
    if blob is None:
        raise OSError("Windows could not encrypt a credential; nothing was saved")
    _LOG.warning("Windows could not encrypt a saved credential permanently; "
                 "it is kept only until you sign out of Windows")
    return _SESSION_PREFIX + base64.b64encode(blob).decode("ascii")


def decrypt(value: str) -> str | None:
    """The credential, or None when this user on this machine cannot decrypt it."""
    try:
        if value.startswith(_SESSION_PREFIX):
            data = _session(base64.b64decode(value[len(_SESSION_PREFIX):], validate=True),
                            protect=False)
            if data is None or not data.startswith(_SESSION_MAGIC):
                return None
            start = len(_SESSION_MAGIC) + 4
            return data[start:start + int.from_bytes(data[start - 4:start], "little")].decode("utf-8")
        if not value.startswith(_PREFIX):
            return value
        data = _dpapi(base64.b64decode(value[len(_PREFIX):], validate=True), protect=False)
        return None if data is None else data.decode("utf-8")
    except ValueError:
        return None


def _is_secret(key: str, secret: bool, root: bool) -> bool:
    return secret or key in _KEYS or (root and key == _KEY_MAP)


def _reveal(node: Any, secret: bool = False, root: bool = False) -> Any:
    if isinstance(node, dict):
        return {k: _reveal(v, _is_secret(k, secret, root)) for k, v in node.items()}
    if isinstance(node, list):
        return [_reveal(v, secret) for v in node]
    if secret and isinstance(node, str):
        return decrypt(node) or ""  # unreadable here: same as not signed in
    return node


def _unreadable(value: Any) -> bool:
    return isinstance(value, str) and decrypt(value) is None


def _seal(node: Any, stored: Any, secret: bool = False, root: bool = False) -> Any:
    """*node* with credentials encrypted. *stored* is what the file holds at the same place:
    a credential that cannot be decrypted here loads as empty, so an empty or missing one
    keeps its stored form instead of being erased by an unrelated save."""
    if isinstance(node, dict):
        old = stored if isinstance(stored, dict) else {}
        out = {k: _seal(v, old.get(k), _is_secret(k, secret, root)) for k, v in node.items()}
        for k, v in old.items():
            if k not in out and _is_secret(k, secret, root) and _unreadable(v):
                out[k] = v
        return out
    if isinstance(node, list):
        old = stored if isinstance(stored, list) else []
        return [_seal(v, old[i] if i < len(old) else None, secret) for i, v in enumerate(node)]
    if secret and node in (None, ""):
        return stored if _unreadable(stored) else node
    if secret and isinstance(node, str):
        if isinstance(stored, str) and stored.startswith(_PREFIX) and decrypt(stored) == node:
            return stored  # unchanged: do not depend on Windows encrypting it again
        return encrypt(node)
    return node


def loads(text: str) -> Any:
    """``json.loads`` for config.json text."""
    return _reveal(json.loads(text), root=True)


def dumps(config: Any, path: Any, **options: Any) -> str:
    """``json.dumps`` for the text about to replace config.json at *path* (hold its lock)."""
    try:
        stored = json.loads(file_lock.read_text(path))
    except (OSError, ValueError):
        stored = None
    return json.dumps(_seal(config, stored, root=True), **options)


def has_plaintext(text: str) -> bool:
    """True when config.json *text* holds a credential this system would encrypt, or one that
    is kept for this sign-in only and can now be tried again."""
    def scan(node: Any, secret: bool = False, root: bool = False) -> bool:
        if isinstance(node, dict):
            return any(scan(v, _is_secret(k, secret, root)) for k, v in node.items())
        if isinstance(node, list):
            return any(scan(v, secret) for v in node)
        if not secret or not isinstance(node, str) or node == "" or node.startswith(_PREFIX):
            return False
        return not node.startswith(_SESSION_PREFIX) or decrypt(node) is not None

    return os.name == "nt" and scan(json.loads(text), root=True)
