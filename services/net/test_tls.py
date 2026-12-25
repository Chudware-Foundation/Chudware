"""Whose word a download takes for a server's certificate, against a local HTTPS server.

Its root certificate is made here, so neither Python nor Windows knows it. Nothing leaves this
computer: every host name leads to the local server.
"""
from __future__ import annotations

import hashlib
import importlib
import os
import socket
import ssl
import sys
import threading
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from types import SimpleNamespace

import pytest
from cryptography import x509
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import NameOID

from services.installer import tool_setup
from services.net import tls
from services.net.test_safe_http_tls import _certificate

ARCHIVE = b"the pinned archive"


@pytest.fixture
def site(tmp_path, monkeypatch):
    root_key, key = (rsa.generate_private_key(public_exponent=65537, key_size=2048) for _ in range(2))
    root_name, name = (x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, text)])
                       for text in ("Fixture root", "tools.fixture"))
    root = _certificate(root_name, root_key, root_name, root_key, ca=True)
    leaf = _certificate(name, key, root_name, root_key, names=("tools.fixture",))
    pem = serialization.Encoding.PEM
    (tmp_path / "root.pem").write_bytes(root.public_bytes(pem))
    (tmp_path / "server.pem").write_bytes(leaf.public_bytes(pem) + key.private_bytes(
        pem, serialization.PrivateFormat.TraditionalOpenSSL, serialization.NoEncryption()))
    served: list[str] = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):  # noqa: N802 - http.server's name
            served.append(self.path)
            self.send_response(200)
            self.end_headers()
            self.wfile.write(ARCHIVE)

        def log_message(self, *_args):
            pass

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    server.handle_error = lambda *_args: None  # a refused handshake is what some tests want
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(tmp_path / "server.pem")
    server.socket = context.wrap_socket(server.socket, server_side=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    resolve = socket.getaddrinfo
    monkeypatch.setattr(socket, "getaddrinfo",
                        lambda _host, port, *args, **options: resolve("127.0.0.1", port, *args, **options))
    for proxy in ("http_proxy", "https_proxy", "all_proxy"):
        monkeypatch.delenv(proxy, raising=False)
        monkeypatch.delenv(proxy.upper(), raising=False)
    monkeypatch.setenv("NO_PROXY", "*")
    monkeypatch.delenv("SSL_CERT_FILE", raising=False)
    monkeypatch.setenv("APPDATA", str(tmp_path / "data"))
    monkeypatch.setattr(tool_setup.time, "sleep", lambda _seconds: None)
    monkeypatch.setattr(urllib.request, "_opener", None)  # each test starts with Python's own

    url = f"https://tools.fixture:{server.server_port}/tool.zip"

    def download(url: str = url) -> bytes:
        """What setup saves of this server's archive."""
        tool = {"url": url, "size": len(ARCHIVE), "sha256": hashlib.sha256(ARCHIVE).hexdigest()}
        saved = tool_setup.download(tool, lambda _have, _total: None)
        content = saved.read_bytes()
        saved.unlink()  # or the next download would find it finished
        return content

    yield SimpleNamespace(url=url, download=download, served=served, root=tmp_path / "root.pem",
                          certificate=leaf.public_bytes(serialization.Encoding.DER))
    server.shutdown()
    server.server_close()


@pytest.mark.skipif(os.name != "nt", reason="only Windows fetches roots when it is asked")
def test_setup_takes_windows_word_for_a_root_python_does_not_have(site, monkeypatch):
    """The Arm toolchain's site: Windows trusts its root, but had not put it in its store yet."""
    with pytest.raises(tool_setup.ToolSetupError, match="unable to get local issuer certificate"):
        site.download()

    asked = []
    monkeypatch.setattr(importlib.import_module("truststore._api"), "_verify_peercerts_impl",
                        lambda _context, chain, server_hostname: asked.append((chain[0], server_hostname)))
    tls.install()
    assert site.download() == ARCHIVE
    assert set(asked) == {(site.certificate, "tools.fixture")}  # truststore asks twice


def test_a_certificate_nobody_vouches_for_is_refused(site):
    tls.install()
    with pytest.raises(tool_setup.ToolSetupError, match="(?i)certificate"):
        site.download()
    with pytest.raises(urllib.error.URLError) as refused:
        urllib.request.urlopen(site.url, timeout=10)
    assert isinstance(refused.value.reason, ssl.SSLCertVerificationError)
    assert site.served == []


def test_a_root_the_administrator_adds_is_trusted_for_its_own_names_only(site, monkeypatch):
    monkeypatch.setenv("SSL_CERT_FILE", str(site.root))
    tls.install()
    assert site.download() == ARCHIVE
    with pytest.raises(tool_setup.ToolSetupError):
        site.download(site.url.replace("tools.", "other."))
    assert site.served == ["/tool.zip"]


def test_the_installed_programs_set_it_up_before_they_download(monkeypatch):
    from services import compiled_entry

    order = []
    monkeypatch.setattr(tls, "install", lambda: order.append("certificates"))
    monkeypatch.setattr(tool_setup, "run", lambda **_options: order.append("download") or {"state": "ready"})
    monkeypatch.setattr(sys, "argv", ["chudware-worker", "--module", "software-gl"])
    with pytest.raises(SystemExit) as stopped:
        compiled_entry.main()
    assert stopped.value.code == 0
    assert order == ["certificates", "download"]
