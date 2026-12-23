# Contract: Signed update manifest — v2

> Producer: `packaging/github_release_manifest.py` (run by `.github/workflows/release.yml`).
> Consumers: the in-app updater (`host/src/update/updater.cpp`) and the Linux install
> script (`packaging/linux/install.sh`). Trust rings: `core/security/release_keys.h`
> (Ed25519) and `core/security/release_pq_keys.h` (ML-DSA-65). Key handling:
> [docs/reference/SIGNING.md](../docs/reference/SIGNING.md).

Every release publishes one manifest per updater target as the GitHub release asset
`update-<platform>-<arch>.json`, where `platform` is `linux`, `windows` or `macos` and
`arch` is `x86_64` or `arm64`. The updater fetches it from
`https://github.com/<repo>/releases/latest/download/` unless `CHUDWARE_UPDATE_MANIFEST_URL`
overrides the URL.

## 1. v1 — Ed25519 (frozen)

The manifest is one flat JSON object:

| field | type | meaning |
|---|---|---|
| `version` | string | semantic version of the offered release |
| `platform` | string | target platform; must equal the client's |
| `arch` | string | target architecture; must equal the client's |
| `key_id` | string | Ed25519 release key id from `release_keys.h` |
| `sha256` | string | lowercase hex SHA-256 of the artifact (64 characters) |
| `size` | integer | artifact size in bytes, greater than zero |
| `signature` | string | canonical base64 of the 64-byte Ed25519 signature |
| `notes_url` | string | release notes; not covered by any signature |
| `url` | string | artifact download URL; optional, not covered by any signature |

The Ed25519 signature covers the NUL-joined preimage

    chudware-artifact-v1 \0 key_id \0 version \0 platform \0 arch \0 sha256

A client accepts the downloaded artifact only if its size and SHA-256 match the
manifest and the signature verifies under the named key. Clients ignore fields they
do not know; `min_supported`, written by early releases, is ignored.

## 2. v2 — hybrid Ed25519 + ML-DSA-65 (append-only amendment)

v2 adds two fields and leaves every v1 field and the v1 preimage unchanged:

| field | type | meaning |
|---|---|---|
| `pq_key_id` | string | ML-DSA-65 release key id from `release_pq_keys.h` |
| `pq_signature` | string | canonical base64 of the 3309-byte ML-DSA-65 signature |

`pq_signature` is a FIPS 204 ML-DSA-65 signature (ML-DSA.Sign, pure variant, empty
context string) over the NUL-joined preimage

    chudware-artifact-pq-v1 \0 key_id \0 pq_key_id \0 version \0 platform \0 arch \0 sha256

The preimage names both key ids, so the ML-DSA-65 signature binds the exact hybrid pair
as well as the artifact identity and digest.

Acceptance rules:

1. A client that trusts at least one ML-DSA-65 key (`hybridRequired()` in
   `release_pq_keys.h`) accepts an update only if size, SHA-256, the v1 Ed25519
   signature **and** the ML-DSA-65 signature all verify. A manifest without
   `pq_key_id`/`pq_signature`, or naming an untrusted ML-DSA key, is rejected. Staged
   updates persist both signatures and are verified again before they are applied.
2. A client that trusts no ML-DSA-65 key, including every client released before v2,
   applies the v1 rules and ignores the v2 fields. A v2 manifest is therefore a valid v1
   manifest, and the rollout needs no flag day.
3. The producer writes the v2 fields exactly when its mirror of the ML-DSA trust ring
   (`RELEASE_PQ_PUBLIC_KEYS`) is non-empty, and refuses to write a manifest whose
   signatures do not verify against the shipped public keys. A release that ships the
   first ML-DSA key therefore also signs its own manifests with it.

The ML-DSA-65 public keys are stored as the canonical base64 of their 1952-byte FIPS 204
encoding. The updater verifies with the first-party, verify-only implementation in
`core/security/mldsa65.{h,cpp}`; the signer is pyca/cryptography.

## 3. Signed checksum list (append-only amendment)

Releases after 0.3.10 publish `SHA256SUMS.sig` beside
`SHA256SUMS`. It is the raw 64-byte Ed25519 signature, by an Ed25519 release key, over the
exact bytes of `SHA256SUMS`, with no domain prefix, so that `openssl pkeyutl -verify -rawin`
checks it without a helper. It cannot be confused with the requests above: they all begin with
`chudware-`, and `SHA256SUMS` begins with a hex digest.

- `SHA256SUMS` lists every other file of the release as `<64 lowercase hex digits>  <name>`,
  one line per name. The signer refuses anything else.
- Package names carry no version. A consumer that needs to know which release the list belongs
  to requires the line of `Chudware-<version>-linux-<arch>.AppImage`.
- `packaging/linux/install.sh` installs a `.deb` or `.rpm` only when the signature verifies
  under a key pinned in the script and the list agrees with the update manifest about the
  AppImage. The AppImage and the in-app updater keep using section 1 and 2.
