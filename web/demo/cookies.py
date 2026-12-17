"""Signed anonymous session handle.

The cookie carries only a random session id and its MAC. There is no account behind
it: the id names one queue entry / container, and the server holds all state. A
tampered or foreign value fails verification and is treated as "no session".
"""

from __future__ import annotations

import base64
import hashlib
import hmac
import re
import secrets

# __Host- makes browsers insist on Secure, Path=/ and no Domain attribute, so a
# sibling subdomain cannot plant or shadow it.
COOKIE_NAME = "__Host-cw_demo"
SID_RE = re.compile(r"[0-9a-f]{24}\Z")
_MAC_RE = re.compile(r"[A-Za-z0-9_-]{43}\Z")
_DOMAIN = b"chudware-demo-session-v1\0"


def new_sid() -> str:
    return secrets.token_hex(12)


def _mac(key: bytes, sid: str) -> str:
    digest = hmac.digest(key, _DOMAIN + sid.encode("ascii"), hashlib.sha256)
    return base64.urlsafe_b64encode(digest).decode("ascii").rstrip("=")


def sign(key: bytes, sid: str) -> str:
    if not SID_RE.fullmatch(sid):
        raise ValueError("malformed session id")
    return f"{sid}.{_mac(key, sid)}"


def verify(key: bytes, value: str | None) -> str | None:
    """The session id inside a genuine cookie value, else None."""
    if not value or len(value) > 128:
        return None
    sid, dot, mac = value.partition(".")
    if not dot or not SID_RE.fullmatch(sid) or not _MAC_RE.fullmatch(mac):
        return None
    if not hmac.compare_digest(mac.encode("ascii"), _mac(key, sid).encode("ascii")):
        return None
    return sid


# Workspace transfer links: "open this workspace in another browser". A bearer token for
# one workspace with an expiry, under its own MAC domain so it can never pass as a cookie.
_TRANSFER_DOMAIN = b"chudware-demo-transfer-v1\0"
_TRANSFER_RE = re.compile(r"([0-9a-f]{24})\.([0-9]{1,12})\.([A-Za-z0-9_-]{43})\Z")


def _transfer_mac(key: bytes, sid: str, expires: int) -> str:
    digest = hmac.digest(key, _TRANSFER_DOMAIN + f"{sid}.{expires}".encode("ascii"), hashlib.sha256)
    return base64.urlsafe_b64encode(digest).decode("ascii").rstrip("=")


def sign_transfer(key: bytes, sid: str, expires: int) -> str:
    if not SID_RE.fullmatch(sid):
        raise ValueError("malformed session id")
    return f"{sid}.{int(expires)}.{_transfer_mac(key, sid, int(expires))}"


def verify_transfer(key: bytes, token: object, now: float) -> str | None:
    """The workspace id in a genuine, unexpired transfer token, else None."""
    if not isinstance(token, str) or len(token) > 128:
        return None
    match = _TRANSFER_RE.fullmatch(token)
    if match is None:
        return None
    sid, expires, mac = match.group(1), int(match.group(2)), match.group(3)
    if expires < now or not hmac.compare_digest(
            mac.encode("ascii"), _transfer_mac(key, sid, expires).encode("ascii")):
        return None
    return sid
