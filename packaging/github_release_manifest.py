#!/usr/bin/env python3
"""Write the signed update manifest the in-app updater polls on GitHub Releases.

The updater (host/src/update/updater.cpp) fetches

    https://github.com/<repo>/releases/latest/download/update-<platform>-<arch>.json

(override: CHUDWARE_UPDATE_MANIFEST_URL), requires every field this tool writes,
downloads ``url`` (GitHub redirects it to its asset CDN) and verifies size,
SHA-256 and the Ed25519 signature over

    chudware-artifact-v1 \\0 key_id \\0 version \\0 platform \\0 arch \\0 sha256

against the public keys in core/security/release_keys.h. ``notes_url`` is not
covered by the signature.

Once an ML-DSA-65 key is listed in RELEASE_PQ_PUBLIC_KEYS (mirroring
core/security/release_pq_keys.h), every manifest also carries ``pq_key_id`` and
``pq_signature``, an ML-DSA-65 signature over

    chudware-artifact-pq-v1 \\0 key_id \\0 pq_key_id \\0 version \\0 platform \\0 arch \\0 sha256

and clients built with that key accept the update only when both signatures
verify. Older clients ignore the extra fields and keep verifying Ed25519
(contracts/update_manifest.md).

The Ed25519 seed is read from CHUDWARE_RELEASE_SIGNING_KEY, the same canonical
base64 32-byte seed packaging/ci_sign.py consumes; the ML-DSA-65 seed from
CHUDWARE_RELEASE_PQ_SIGNING_KEY, the canonical base64 of the 32-byte FIPS 204
seed. Each produced signature is verified against the in-repo public key for its
key id before anything is written, so a secret that does not match the shipped
keyring fails here instead of in every installed client.

  python packaging/github_release_manifest.py dist/Chudware-0.2.0-linux-x86_64.AppImage \\
      --platform linux --arch x86_64 --version 0.2.0 --tag v0.2.0
"""
from __future__ import annotations

import argparse
import base64
import binascii
import json
import os
import re
import sys
import urllib.parse
from pathlib import Path
from typing import Any

try:
    from packaging.artifact_names import canonical_artifact, split_version
    from packaging.ci_sign import artifact_pq_preimage, artifact_preimage, file_sha256, load_signing_key
    from packaging.sign_release import SigningError, sign_request_with_key
except ImportError:  # direct execution from packaging/
    from artifact_names import canonical_artifact, split_version  # type: ignore[no-redef]
    from ci_sign import (  # type: ignore[no-redef]
        artifact_pq_preimage, artifact_preimage, file_sha256, load_signing_key)
    from sign_release import SigningError, sign_request_with_key  # type: ignore[no-redef]

DEFAULT_REPO = "Chudware-Foundation/Chudware"
DEFAULT_KEY_ID = "release-ci-v1"
DEFAULT_PQ_KEY_ID = "release-ci-mldsa65-v1"
PQ_KEY_ENV = "CHUDWARE_RELEASE_PQ_SIGNING_KEY"
PLATFORMS = ("linux", "windows", "macos")
ARCHES = ("x86_64", "arm64")
# Release trust ring; must equal the packaged (non-developer) keys in
# core/security/release_keys.h. test_github_release_manifest.py enforces that.
RELEASE_PUBLIC_KEYS = {
    "release-v1": bytes.fromhex("29acbae141bccaf0b22e1a94d34d0bc7361e526d0bfe12c89794bc9322966dd7"),
    "release-ci-v1": bytes.fromhex("d7434dc67f4d6e11cd4c8ced9b5ebbccf2e1477b5949d52d7685b6ca43a010f6"),
}
# ML-DSA-65 release trust ring (canonical base64 of the 1952-byte FIPS 204 public
# key); must equal the production entries of core/security/release_pq_keys.h.
# While it is non-empty, every manifest carries the hybrid ML-DSA-65 signature.
RELEASE_PQ_PUBLIC_KEYS: dict[str, str] = {
    "release-ci-mldsa65-v1": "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",
}
_REPO_RE = re.compile(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+")
_TAG_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*")


def manifest_name(platform: str, arch: str) -> str:
    return f"update-{platform}-{arch}.json"


def _validate(args: argparse.Namespace) -> None:
    try:
        split_version(args.version)
    except ValueError as exc:
        raise SigningError(str(exc)) from exc
    if not _REPO_RE.fullmatch(args.repo):
        raise SigningError("--repo must be OWNER/REPO")
    if not _TAG_RE.fullmatch(args.tag):
        raise SigningError("--tag must be a plain release tag")
    if args.key_id not in RELEASE_PUBLIC_KEYS:
        raise SigningError(f"unknown release key id: {args.key_id!r}")
    if RELEASE_PQ_PUBLIC_KEYS and args.pq_key_id not in RELEASE_PQ_PUBLIC_KEYS:
        raise SigningError(f"unknown ML-DSA-65 release key id: {args.pq_key_id!r}")
    try:
        expected = canonical_artifact(args.version, args.platform, args.arch)
    except ValueError as exc:
        raise SigningError(str(exc)) from exc
    if args.artifact.name != expected:
        raise SigningError(
            f"artifact must use the updater's canonical name {expected!r}, not {args.artifact.name!r}")
    if not args.artifact.is_file():
        raise SigningError(f"artifact does not exist: {args.artifact}")


def _verify(key_id: str, preimage: bytes, signature: str) -> None:
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey

    try:
        Ed25519PublicKey.from_public_bytes(RELEASE_PUBLIC_KEYS[key_id]).verify(
            base64.b64decode(signature, validate=True), preimage)
    except (InvalidSignature, ValueError) as exc:
        raise SigningError(
            f"signature does not verify against the shipped {key_id} public key; "
            "the signing secret and core/security/release_keys.h disagree") from exc


def load_pq_signing_key() -> Any:
    """Return the ML-DSA-65 key from its canonical base64 32-byte FIPS 204 seed."""
    from cryptography.hazmat.primitives.asymmetric.mldsa import MLDSA65PrivateKey

    value = os.environ.get(PQ_KEY_ENV, "").strip()
    if not value:
        raise SigningError(
            f"{PQ_KEY_ENV} is not set; clients that trust an ML-DSA-65 key reject "
            "updates without the hybrid signature")
    try:
        seed = bytearray(base64.b64decode(value, validate=True))
    except (ValueError, binascii.Error) as exc:
        raise SigningError(f"{PQ_KEY_ENV} must be canonical base64") from exc
    try:
        if len(seed) != 32 or base64.b64encode(seed).decode("ascii") != value:
            raise SigningError(f"{PQ_KEY_ENV} must be the canonical base64 32-byte ML-DSA-65 seed")
        return MLDSA65PrivateKey.from_seed_bytes(bytes(seed))
    finally:
        for index in range(len(seed)):
            seed[index] = 0


def _sign_pq(pq_key_id: str, preimage: bytes) -> str:
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives.asymmetric.mldsa import MLDSA65PublicKey

    signature = load_pq_signing_key().sign(preimage)
    try:
        MLDSA65PublicKey.from_public_bytes(
            base64.b64decode(RELEASE_PQ_PUBLIC_KEYS[pq_key_id], validate=True)).verify(
                signature, preimage)
    except (InvalidSignature, ValueError) as exc:
        raise SigningError(
            f"ML-DSA-65 signature does not verify against the shipped {pq_key_id} public key; "
            "the signing secret and core/security/release_pq_keys.h disagree") from exc
    return base64.b64encode(signature).decode("ascii")


def build_manifest(args: argparse.Namespace) -> dict[str, Any]:
    _validate(args)
    size = args.artifact.stat().st_size
    sha256 = file_sha256(args.artifact)
    if args.artifact.stat().st_size != size or size == 0:
        raise SigningError("artifact changed or is empty while hashing")
    preimage = artifact_preimage(args.key_id, args.version, args.platform, args.arch, sha256)
    key, key_bytes = load_signing_key()
    try:
        signature = sign_request_with_key("artifact", preimage, key)
    finally:
        for index in range(len(key_bytes)):
            key_bytes[index] = 0
    _verify(args.key_id, preimage, signature)
    hybrid: dict[str, str] = {}
    if RELEASE_PQ_PUBLIC_KEYS:
        pq_preimage = artifact_pq_preimage(args.key_id, args.pq_key_id, args.version,
                                           args.platform, args.arch, sha256)
        hybrid = {"pq_key_id": args.pq_key_id,
                  "pq_signature": _sign_pq(args.pq_key_id, pq_preimage)}
    tag = urllib.parse.quote(args.tag, safe="")
    return {
        **hybrid,
        "version": args.version,
        "platform": args.platform,
        "arch": args.arch,
        "key_id": args.key_id,
        "sha256": sha256,
        "size": size,
        "signature": signature,
        "notes_url": args.notes_url or f"https://github.com/{args.repo}/releases/tag/{tag}",
        "url": f"https://github.com/{args.repo}/releases/download/{tag}/"
               f"{urllib.parse.quote(args.artifact.name, safe='')}",
    }


def write_manifest(manifest: dict[str, Any], output_dir: Path) -> Path:
    output_dir.mkdir(parents=True, exist_ok=True)
    path = output_dir / manifest_name(manifest["platform"], manifest["arch"])
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
    with os.fdopen(fd, "w", encoding="utf-8") as stream:
        stream.write(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    return path


def parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("artifact", type=Path, help="the release asset the updater installs")
    ap.add_argument("--platform", choices=PLATFORMS, required=True)
    ap.add_argument("--arch", choices=ARCHES, required=True)
    ap.add_argument("--version", required=True)
    ap.add_argument("--tag", required=True, help="GitHub release tag the asset is attached to")
    ap.add_argument("--repo", default=DEFAULT_REPO, help=f"OWNER/REPO (default {DEFAULT_REPO})")
    ap.add_argument("--key-id", default=DEFAULT_KEY_ID, help=f"release key id (default {DEFAULT_KEY_ID})")
    ap.add_argument("--pq-key-id", default=DEFAULT_PQ_KEY_ID,
                    help=f"ML-DSA-65 release key id (default {DEFAULT_PQ_KEY_ID}); used once "
                         "RELEASE_PQ_PUBLIC_KEYS lists a key")
    ap.add_argument("--notes-url", help="release notes URL (default: the release page)")
    ap.add_argument("--output-dir", type=Path, help="default: the artifact's directory")
    return ap


def main(argv: list[str] | None = None) -> int:
    args = parser().parse_args(argv)
    try:
        manifest = build_manifest(args)
        path = write_manifest(manifest, args.output_dir or args.artifact.parent)
    except (OSError, SigningError) as exc:
        print(f"github_release_manifest: error: {exc}", file=sys.stderr)
        return 2
    print(path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
