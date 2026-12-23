# Release signing

Chudware releases carry two independent kinds of signature:

1. **Release signatures (required).** Ed25519 signatures over every payload
   manifest and every update manifest. The application and the in-app updater
   verify them against public keys compiled into
   `core/security/release_keys.h`. They are what makes an update trustworthy.
   Update manifests can also carry an ML-DSA-65 signature, the post-quantum
   half of a hybrid signature (see below).
2. **Platform code signing (optional).** Authenticode on Windows and a
   Developer ID signature plus notarization on macOS. These only affect
   SmartScreen and Gatekeeper prompts; they add no trust the updater relies on.

[RELEASING.md](RELEASING.md) describes the release workflow that uses these
values; [CI.md](CI.md) lists every secret.

## Ed25519 release keys

`core/security/release_keys.h` trusts two keys:

| Key id | Private half | Used by |
|---|---|---|
| `release-ci-v1` | `CHUDWARE_RELEASE_SIGNING_KEY` repository secret | `release.yml`, through `packaging/ci_sign.py` and `packaging/github_release_manifest.py` |
| `release-v1` | Age-encrypted file kept offline by the maintainer | Signing a prepared request by hand with `packaging/sign_release.py` |

The secret is the canonical base64 encoding of the 32-byte Ed25519 seed, not a
PEM file. Every signing tool takes the expected public key and refuses to sign
if the seed does not match it.

### Creating a key

Generate the seed on a trusted machine and send it straight to the repository
secret:

```bash
umask 077
python3 - > release-key.b64 <<'PY'
import base64
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
key = Ed25519PrivateKey.generate()
seed = key.private_bytes(serialization.Encoding.Raw, serialization.PrivateFormat.Raw,
                         serialization.NoEncryption())
public = key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
print(base64.b64encode(seed).decode())
print("public key:", public.hex(), file=__import__("sys").stderr)
PY
gh secret set CHUDWARE_RELEASE_SIGNING_KEY --repo Chudware-Foundation/Chudware < release-key.b64
shred -u release-key.b64
```

Keep an encrypted offline backup of the seed if losing it would be a problem;
GitHub secrets cannot be read back.

### Rotating a key

Clients only trust keys compiled into them, so rotation takes two releases:

1. Add the new public key under a new id (for example `release-ci-v2`) to
   `core/security/release_keys.h`, to `RELEASE_PUBLIC_KEYS` in
   `packaging/github_release_manifest.py` and to `release_public_key` in
   `packaging/linux/install.sh`. Release that build, signed with the
   old key.
2. Once users have updated, replace the secret, set `CHUDWARE_RELEASE_KEY_ID`
   and `CHUDWARE_RELEASE_PUBLIC_KEY` in `.github/workflows/release.yml` to the
   new key, and release again.

Remove the old key from the trust ring only after no supported version still
needs it. If a private key leaks, remove its public key in the next release
and publish a security advisory directing users to a verified replacement.
Already-installed clients cannot have their compiled trust keys remotely revoked.
Updates remain optional; there is no minimum-version lockout.

## ML-DSA-65 hybrid update signatures

Update manifests support a hybrid signature: the Ed25519 signature above plus
an ML-DSA-65 (FIPS 204) signature over the same artifact identity and digest.
[contracts/update_manifest.md](../../contracts/update_manifest.md) defines the
fields and preimages. A client built with at least one ML-DSA-65 key in
`core/security/release_pq_keys.h` installs an update only when **both**
signatures verify. Clients built without one, including every release before the
scheme, ignore the extra fields and keep verifying Ed25519, so they keep updating.
That lets the switch happen in one release.

The scheme covers the in-app update path: the update manifest signs the SHA-256
of the whole artifact, inner payload included. Payload manifests that
`chudware-hostd` and the installers check, the Linux `install.sh` verifier and
the platform publisher policy still use Ed25519 alone.

| Key id | Private half | Used by |
|---|---|---|
| `release-ci-mldsa65-v1` | `CHUDWARE_RELEASE_PQ_SIGNING_KEY` repository secret | `release.yml` publish job, through `packaging/github_release_manifest.py` |

The secret is the canonical base64 encoding of the 32-byte FIPS 204 seed (the
`ξ` from which ML-DSA.KeyGen derives the key pair), not a PEM file. The scheme
is on: `release-ci-mldsa65-v1` was generated on 2026-12-18 and is listed in both
trust rings, so every release from then on writes hybrid manifests and requires
the secret. Builds from before that release trust no
production key and verify Ed25519 alone.

### Turning it on

1. On a trusted machine, generate the seed and print only the public key. Use the
   `cryptography` release pinned in `packaging/requirements-release.txt` (50.0.0),
   which provides ML-DSA:

   ```bash
   umask 077
   python3 - > release-pq-key.b64 <<'PY'
   import base64, sys
   from cryptography.hazmat.primitives.asymmetric.mldsa import MLDSA65PrivateKey
   key = MLDSA65PrivateKey.generate()
   print(base64.b64encode(key.private_bytes_raw()).decode())
   print("public key:", base64.b64encode(key.public_key().public_bytes_raw()).decode(),
         file=sys.stderr)
   PY
   ```

2. Store the seed as the repository secret and keep an encrypted offline backup
   if you want one (GitHub secrets cannot be read back), then destroy the file:

   ```bash
   gh secret set CHUDWARE_RELEASE_PQ_SIGNING_KEY --repo Chudware-Foundation/Chudware < release-pq-key.b64
   shred -u release-pq-key.b64
   ```

3. Put the printed public key in both trust rings, under the same id:
   - `core/security/release_pq_keys.h`: replace the commented production
     example with `PqKey{"release-ci-mldsa65-v1", "<public key>"},` on one line.
   - `packaging/github_release_manifest.py`:
     `RELEASE_PQ_PUBLIC_KEYS = {"release-ci-mldsa65-v1": "<public key>"}`.

   `packaging/test_github_release_manifest.py` fails if the two differ.

4. Release. The publish job now requires the secret and writes `pq_key_id` and
   `pq_signature` into every `update-*.json`, after checking the signature
   against the shipped public key. Installed clients update to this release on
   Ed25519. From this release on, clients require both signatures.

Do not remove the last production key from a later build: a build that trusts
no ML-DSA-65 key goes back to accepting Ed25519 alone.

### Rotating an ML-DSA-65 key

Rotate it in two releases, as with the Ed25519 keys. First add the new public key
under a new id (for example `release-ci-mldsa65-v2`) to both trust rings and
release, still signing with the old key. Then replace the secret, set
`CHUDWARE_RELEASE_PQ_KEY_ID` in `.github/workflows/release.yml` to the new id,
and release again. Remove the old key once no supported version needs it.

## Windows code signing through SignPath Foundation

Chudware has applied to the [SignPath Foundation](https://signpath.org) program, which signs
open-source releases for free. `release.yml` is ready for it and stays unsigned until the
repository variable exists. After acceptance:

1. Install the SignPath GitHub App on the repository.
2. On signpath.io, create the project `chudware`, a signing policy `release-signing` whose approver
   is the maintainer, and the two artifact configurations below.
3. Store the submitter's API token as the secret `SIGNPATH_API_TOKEN`, and the organization id as
   the repository *variable* `SIGNPATH_ORGANIZATION_ID`.

Setting the variable moves the Windows jobs to GitHub-hosted runners, which SignPath requires, and
builds without LTO so they fit the six-hour limit. Each release then waits for two approvals on
signpath.io, 90 minutes each: first Chudware's own programs, then the installer and the MSI made
from them. Third-party DLLs are packaged as their authors built them.

Configuration `programs`:

```xml
<artifact-configuration xmlns="http://signpath.io/artifact-configuration/v1">
  <zip-file>
    <pe-file-set product-name="Chudware">
      <include path="*.exe" max-matches="unbounded" />
      <include path="*.dll" max-matches="unbounded" />
      <for-each><authenticode-sign /></for-each>
    </pe-file-set>
  </zip-file>
</artifact-configuration>
```

Configuration `installers`:

```xml
<artifact-configuration xmlns="http://signpath.io/artifact-configuration/v1">
  <zip-file>
    <pe-file path="Chudware-Setup-*.exe" product-name="Chudware"><authenticode-sign /></pe-file>
    <msi-file path="Chudware-*.msi"><authenticode-sign /></msi-file>
  </zip-file>
</artifact-configuration>
```

Every program carries the product name `Chudware` and the release version:
`chudware_version_resource()` in CMake, the sidecar launcher's `packaging/launcher/sidecar_launcher.rc.in`, and
`VersionInfo*` in `chudware.iss`.

## Windows code signing with a certificate (optional)

Without a certificate the release ships unsigned installers, the build prints
`WARNING: unsigned build — SmartScreen/Gatekeeper will warn users`, and the
release notes say so.

To sign, obtain an Authenticode code-signing certificate (OV or EV) for the
publishing entity and store it as two repository secrets:

| Secret | Value |
|---|---|
| `CHUDWARE_WINDOWS_CERTIFICATE` | Base64-encoded PFX containing the certificate, its chain and private key |
| `CHUDWARE_WINDOWS_CERTIFICATE_PASSWORD` | The PFX password |

The `windows` job imports the PFX into the runner's `CurrentUser\My` store and
exports the certificate's subject as `CHUDWARE_SIGN_IDENTITY`.
`services/installer/build_release.py` and `services/installer/build_msi.py` then
run `signtool sign /n <subject> /fd SHA256 /tr http://timestamp.digicert.com /td SHA256`
and `signtool verify /pa` on the installer and the MSI.

Certificates issued since 2023 keep their private key in a hardware token or a
cloud HSM and cannot be exported as a PFX. To use one of those, replace the
import step in `release.yml` with the provider's signtool integration and keep
exporting the certificate subject as `CHUDWARE_SIGN_IDENTITY`.

Check a signed installer with `signtool verify /pa /v Chudware-Setup-<v>-x86_64.exe`.

## macOS signing and notarization (optional)

Without a certificate the app carries no Developer ID signature. Gatekeeper
blocks the first launch until the user allows it under **System Settings >
Privacy & Security > Open Anyway**, and the release notes say so.

To sign, enroll in the Apple Developer Program, create a **Developer ID
Application** certificate, export it with its private key as a `.p12`, and set:

| Secret | Value |
|---|---|
| `CHUDWARE_MACOS_CERTIFICATE` | Base64-encoded `.p12` |
| `CHUDWARE_MACOS_CERTIFICATE_PASSWORD` | The `.p12` password |
| `CHUDWARE_NOTARY_APPLE_ID` | Apple ID used for notarization |
| `CHUDWARE_NOTARY_TEAM_ID` | Developer team ID |
| `CHUDWARE_NOTARY_PASSWORD` | App-specific password for that Apple ID |

The `macos` job imports the identity into a temporary keychain, exports it as
`CHUDWARE_SIGN_IDENTITY`, and stores the notarization credentials as the
keychain profile named in `CHUDWARE_NOTARIZE_PROFILE`.
`packaging/macos/build_app.sh` signs the nested Mach-O payloads, then signs the
outer bundle with the hardened runtime (Oh My Pi is not bundled; the app uses the
user's official `omp`). The script submits the zip with `notarytool --wait`, staples the
ticket and rebuilds the zip. The notarization secrets are optional; without
them the app is signed but not notarized.

Check a signed app with:

```bash
codesign --verify --deep --strict --verbose=2 Chudware.app
spctl --assess --type execute --verbose=4 Chudware.app
```

## Linux

AppImage, `.deb` and `.rpm` packages are not GPG-signed. Their integrity comes
from `SHA256SUMS`, which `SHA256SUMS.sig` signs with the Ed25519 release key, from
the signed update manifest for the AppImage, and from the signed payload manifest
that `chudware-hostd` verifies at startup. `install.sh` checks these signatures
against the keys pinned in it.

To check a release by hand, on any platform with OpenSSL 3, save the public key
and verify the list, then the files:

```bash
cat > chudware-release.pem <<'PEM'
-----BEGIN PUBLIC KEY-----
MCowBQYDK2VwAyEA10NNxn9NbhHNTIztm167zPLhR3tZSdUtdoW2ykOgEPY=
-----END PUBLIC KEY-----
PEM
openssl pkeyutl -verify -pubin -inkey chudware-release.pem -rawin -in SHA256SUMS -sigfile SHA256SUMS.sig
sha256sum --check --ignore-missing SHA256SUMS
```

The key is `release-ci-v1` from `core/security/release_keys.h`. Releases up to 0.3.10
have no `SHA256SUMS.sig`.
