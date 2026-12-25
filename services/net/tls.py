"""HTTPS on Windows, with Windows itself judging the server's certificate.

Python hands OpenSSL the root certificates that are in the Windows certificate store. A new PC
has only a few there: Windows trusts many more, and fetches each one when a program first asks
Windows about a server that uses it. OpenSSL never asks, so a download failed with
CERTIFICATE_VERIFY_FAILED ("unable to get local issuer certificate") until a browser or another
program had met the same root. The Arm toolchain, behind GlobalSign Root E46, could not be set
up for that reason. truststore puts the question to Windows, which fetches the missing root.

Elsewhere the system's certificates are all on disk and Python's own check is right.
"""
from __future__ import annotations

import http.client
import os
import ssl
import urllib.request


def client_context() -> ssl.SSLContext:
    """A verifying context for one connection. Do not share it: truststore holds a lock on it
    during the handshake, so a server that does not answer would hold up every other."""
    if os.name != "nt":
        return ssl.create_default_context()
    import truststore

    context = truststore.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.set_default_verify_paths()  # SSL_CERT_FILE still adds roots, as in Python's own
    return context


class _HTTPSHandler(urllib.request.HTTPSHandler):
    def __init__(self) -> None:
        # Not HTTPSHandler's: it loads the whole certificate store for a context nobody uses.
        urllib.request.AbstractHTTPHandler.__init__(self)

    def https_open(self, request: urllib.request.Request) -> http.client.HTTPResponse:
        context = client_context()
        context.set_alpn_protocols(["http/1.1"])  # as http.client's own context does
        return self.do_open(http.client.HTTPSConnection, request, context=context)


def install() -> None:
    """Make every ``urllib.request.urlopen`` of this process connect with :func:`client_context`.
    Each program calls it once at its start; it loads nothing until the first HTTPS request."""
    if os.name == "nt":
        urllib.request.install_opener(urllib.request.build_opener(_HTTPSHandler))
