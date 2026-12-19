"""The GitHub Releases update manifest must satisfy the updater's security contract."""
from __future__ import annotations

import base64
import hashlib
import json
import re
import sys
from pathlib import Path

import pytest
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey
from cryptography.hazmat.primitives.serialization import Encoding, NoEncryption, PrivateFormat, PublicFormat

sys.path.insert(0, str(Path(__file__).resolve().parent))
import github_release_manifest as tool  # noqa: E402


@pytest.fixture
def signer(monkeypatch):
    key = Ed25519PrivateKey.generate()
    seed = key.private_bytes(Encoding.Raw, PrivateFormat.Raw, NoEncryption())
    public = key.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)
    monkeypatch.setitem(tool.RELEASE_PUBLIC_KEYS, "release-ci-v1", public)
    monkeypatch.setenv("CHUDWARE_RELEASE_SIGNING_KEY", base64.b64encode(seed).decode("ascii"))
    # The production ML-DSA ring is non-empty, so every manifest also needs the
    # hybrid half: stand in a throwaway ML-DSA-65 key for it.
    pq = MLDSA65PrivateKey.generate()
    monkeypatch.setitem(tool.RELEASE_PQ_PUBLIC_KEYS, "release-ci-mldsa65-v1",
                        base64.b64encode(pq.public_key().public_bytes_raw()).decode("ascii"))
    monkeypatch.setenv(tool.PQ_KEY_ENV, base64.b64encode(pq.private_bytes_raw()).decode("ascii"))
    return public


def _artifact(tmp_path: Path, name: str) -> Path:
    path = tmp_path / name
    path.write_bytes(b"inert release artifact fixture")
    return path


@pytest.mark.parametrize("platform, arch, name", [
    ("linux", "x86_64", "Chudware-0.2.0-linux-x86_64.AppImage"),
    ("windows", "x86_64", "Chudware-Setup-0.2.0-x86_64.exe"),
    ("macos", "arm64", "Chudware-0.2.0-macos-arm64.zip"),
])
def test_manifest_download_metadata_and_signature(tmp_path, signer, platform, arch, name):
    artifact = _artifact(tmp_path, name)
    out = tmp_path / "out"
    assert tool.main([str(artifact), "--platform", platform, "--arch", arch, "--version", "0.2.0",
                      "--tag", "v0.2.0", "--output-dir", str(out)]) == 0

    manifest = json.loads((out / f"update-{platform}-{arch}.json").read_text(encoding="utf-8"))
    assert "min_supported" not in manifest
    digest = hashlib.sha256(artifact.read_bytes()).hexdigest()
    assert manifest["sha256"] == digest
    assert manifest["size"] == artifact.stat().st_size
    assert manifest["url"] == f"https://github.com/Chudware-Foundation/Chudware/releases/download/v0.2.0/{name}"
    assert manifest["notes_url"] == "https://github.com/Chudware-Foundation/Chudware/releases/tag/v0.2.0"
    preimage = b"\0".join(value.encode("ascii") for value in (
        "chudware-artifact-v1", "release-ci-v1", "0.2.0", platform, arch, digest))
    Ed25519PublicKey.from_public_bytes(signer).verify(base64.b64decode(manifest["signature"]), preimage)


def test_a_secret_outside_the_shipped_keyring_writes_nothing(tmp_path, signer, monkeypatch, capsys):
    other = Ed25519PrivateKey.generate().public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)
    monkeypatch.setitem(tool.RELEASE_PUBLIC_KEYS, "release-ci-v1", other)
    artifact = _artifact(tmp_path, "Chudware-0.2.0-linux-x86_64.AppImage")
    assert tool.main([str(artifact), "--platform", "linux", "--arch", "x86_64", "--version", "0.2.0",
                      "--tag", "v0.2.0"]) == 2
    assert "core/security/release_keys.h disagree" in capsys.readouterr().err
    assert not (tmp_path / "update-linux-x86_64.json").exists()


@pytest.mark.parametrize("args, message", [
    (["--platform", "linux", "--arch", "x86_64", "--version", "0.3.0", "--tag", "v0.3.0"], "canonical name"),
    (["--platform", "linux", "--arch", "arm64", "--version", "0.2.0", "--tag", "v0.2.0"], "unsupported platform"),
    (["--platform", "linux", "--arch", "x86_64", "--version", "0.2.0", "--tag", "v0.2.0",
      "--key-id", "dev-test-v1"], "unknown release key id"),
    (["--platform", "linux", "--arch", "x86_64", "--version", "0.2.0", "--tag", "../v0.2.0"], "plain release tag"),
])
def test_mismatched_identity_is_refused_before_signing(tmp_path, signer, monkeypatch, capsys, args, message):
    def forbidden():
        raise AssertionError("the signing key must not be loaded for an invalid request")

    monkeypatch.setattr(tool, "load_signing_key", forbidden)
    artifact = _artifact(tmp_path, "Chudware-0.2.0-linux-x86_64.AppImage")
    assert tool.main([str(artifact), *args]) == 2
    assert message in capsys.readouterr().err


def test_existing_manifest_is_never_replaced(tmp_path, signer):
    artifact = _artifact(tmp_path, "Chudware-0.2.0-linux-x86_64.AppImage")
    existing = tmp_path / "update-linux-x86_64.json"
    existing.write_text("{}\n", encoding="utf-8")
    assert tool.main([str(artifact), "--platform", "linux", "--arch", "x86_64", "--version", "0.2.0",
                      "--tag", "v0.2.0"]) == 2
    assert existing.read_text(encoding="utf-8") == "{}\n"


# --- Hybrid Ed25519 + ML-DSA-65 (contracts/update_manifest.md) ---------------

from cryptography.exceptions import InvalidSignature  # noqa: E402
from cryptography.hazmat.primitives.asymmetric.mldsa import (  # noqa: E402
    MLDSA65PrivateKey,
    MLDSA65PublicKey,
)

_LINUX = ["--platform", "linux", "--arch", "x86_64", "--version", "0.2.0", "--tag", "v0.2.0"]
_LINUX_NAME = "Chudware-0.2.0-linux-x86_64.AppImage"


def _pq_preimage(manifest: dict) -> bytes:
    return b"\0".join(value.encode("ascii") for value in (
        "chudware-artifact-pq-v1", manifest["key_id"], manifest["pq_key_id"], manifest["version"],
        manifest["platform"], manifest["arch"], manifest["sha256"]))


def _legacy_client_accepts(manifest: dict, public: bytes) -> bool:
    """What a pre-hybrid client checks: its required fields and the Ed25519 signature."""
    required = ("version", "platform", "arch", "key_id", "sha256", "size", "signature", "notes_url")
    if any(field not in manifest for field in required):
        return False
    preimage = b"\0".join(value.encode("ascii") for value in (
        "chudware-artifact-v1", manifest["key_id"], manifest["version"], manifest["platform"],
        manifest["arch"], manifest["sha256"]))
    try:
        Ed25519PublicKey.from_public_bytes(public).verify(
            base64.b64decode(manifest["signature"]), preimage)
    except InvalidSignature:
        return False
    return True


@pytest.fixture
def pq_signer(monkeypatch):
    key = MLDSA65PrivateKey.generate()
    public = key.public_key().public_bytes_raw()
    monkeypatch.setitem(tool.RELEASE_PQ_PUBLIC_KEYS, "release-ci-mldsa65-v1",
                        base64.b64encode(public).decode("ascii"))
    monkeypatch.setenv(tool.PQ_KEY_ENV, base64.b64encode(key.private_bytes_raw()).decode("ascii"))
    return public


def test_hybrid_manifest_carries_both_signatures(tmp_path, signer, pq_signer):
    artifact = _artifact(tmp_path, _LINUX_NAME)
    assert tool.main([str(artifact), *_LINUX, "--output-dir", str(tmp_path / "out")]) == 0
    manifest = json.loads((tmp_path / "out" / "update-linux-x86_64.json").read_text(encoding="utf-8"))
    assert manifest["pq_key_id"] == "release-ci-mldsa65-v1"
    MLDSA65PublicKey.from_public_bytes(pq_signer).verify(
        base64.b64decode(manifest["pq_signature"]), _pq_preimage(manifest))
    # Installed pre-hybrid clients keep updating from the same manifest.
    assert _legacy_client_accepts(manifest, signer)
    # The ML-DSA signature is bound to its key pair and identity: another
    # version or Ed25519 key id does not verify.
    with pytest.raises(InvalidSignature):
        MLDSA65PublicKey.from_public_bytes(pq_signer).verify(
            base64.b64decode(manifest["pq_signature"]),
            _pq_preimage({**manifest, "version": "0.2.1"}))
    with pytest.raises(InvalidSignature):
        MLDSA65PublicKey.from_public_bytes(pq_signer).verify(
            base64.b64decode(manifest["pq_signature"]),
            _pq_preimage({**manifest, "key_id": "release-v1"}))


def test_empty_pq_ring_writes_a_legacy_manifest(tmp_path, signer, monkeypatch):
    monkeypatch.setattr(tool, "RELEASE_PQ_PUBLIC_KEYS", {})
    monkeypatch.delenv(tool.PQ_KEY_ENV, raising=False)
    artifact = _artifact(tmp_path, _LINUX_NAME)
    assert tool.main([str(artifact), *_LINUX, "--output-dir", str(tmp_path / "out")]) == 0
    manifest = json.loads((tmp_path / "out" / "update-linux-x86_64.json").read_text(encoding="utf-8"))
    assert "pq_key_id" not in manifest and "pq_signature" not in manifest
    assert _legacy_client_accepts(manifest, signer)


def test_trusted_pq_key_without_its_secret_writes_nothing(tmp_path, signer, pq_signer, monkeypatch, capsys):
    monkeypatch.delenv(tool.PQ_KEY_ENV)
    artifact = _artifact(tmp_path, _LINUX_NAME)
    assert tool.main([str(artifact), *_LINUX]) == 2
    assert "CHUDWARE_RELEASE_PQ_SIGNING_KEY is not set" in capsys.readouterr().err
    assert not (tmp_path / "update-linux-x86_64.json").exists()


def test_pq_secret_outside_the_shipped_ring_writes_nothing(tmp_path, signer, pq_signer, monkeypatch, capsys):
    other = MLDSA65PrivateKey.generate().public_key().public_bytes_raw()
    monkeypatch.setitem(tool.RELEASE_PQ_PUBLIC_KEYS, "release-ci-mldsa65-v1",
                        base64.b64encode(other).decode("ascii"))
    artifact = _artifact(tmp_path, _LINUX_NAME)
    assert tool.main([str(artifact), *_LINUX]) == 2
    assert "core/security/release_pq_keys.h disagree" in capsys.readouterr().err
    assert not (tmp_path / "update-linux-x86_64.json").exists()


@pytest.mark.parametrize("value", ["", "not base64!", base64.b64encode(bytes(31)).decode("ascii"),
                                   "-----BEGIN PRIVATE KEY-----"])
def test_malformed_pq_secret_is_refused(tmp_path, signer, pq_signer, monkeypatch, capsys, value):
    monkeypatch.setenv(tool.PQ_KEY_ENV, value)
    artifact = _artifact(tmp_path, _LINUX_NAME)
    assert tool.main([str(artifact), *_LINUX]) == 2
    assert tool.PQ_KEY_ENV in capsys.readouterr().err
    assert not (tmp_path / "update-linux-x86_64.json").exists()


def test_unknown_pq_key_id_is_refused_before_signing(tmp_path, signer, pq_signer, monkeypatch, capsys):
    def forbidden():
        raise AssertionError("the signing key must not be loaded for an invalid request")

    monkeypatch.setattr(tool, "load_signing_key", forbidden)
    artifact = _artifact(tmp_path, _LINUX_NAME)
    assert tool.main([str(artifact), *_LINUX, "--pq-key-id", "dev-test-mldsa65-v1"]) == 2
    assert "unknown ML-DSA-65 release key id" in capsys.readouterr().err


def test_pq_ring_mirrors_the_production_keys_compiled_into_the_updater():
    header = (Path(__file__).resolve().parents[1] / "core" / "security" / "release_pq_keys.h").read_text(
        encoding="utf-8")
    production = header.split("#ifdef CHUDWARE_DEVELOPER_BUILD", 1)[0]
    compiled = dict(re.findall(r'^\s*PqKey\{"([^"]+)",\s*"([A-Za-z0-9+/=]+)"\}', production, re.M))
    assert compiled == tool.RELEASE_PQ_PUBLIC_KEYS
    for key in compiled.values():
        MLDSA65PublicKey.from_public_bytes(base64.b64decode(key, validate=True))
