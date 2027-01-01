# Releasing Chudware

Browser containers and native installers have independent publication paths.
The browser path is [`.github/workflows/self-host.yml`](../../.github/workflows/self-host.yml);
the native path is [`.github/workflows/release.yml`](../../.github/workflows/release.yml).
The public MIT source is at https://github.com/Chudware-Foundation/Chudware.
The browser image is public at `ghcr.io/chudware-foundation/chudware-web`; the default
quickstart downloads its `edge` channel. Existing native releases are
prereleases/runtime assets, not a public stable desktop installer.

Native installers use signed update and payload manifests. Signing keys and
optional platform certificates remain described in [SIGNING.md](SIGNING.md).
The complete workflow inventory is in [CI.md](CI.md).

## One-click, complete installers

Every published installer must leave a complete Chudware behind after one click: it sets up
every runtime, tool and data set the features use before it finishes. The Microsoft Store
version does the same at its first launch instead: it downloads about 3 GB (11.4 GB on disk)
automatically in the background, and the status bar can pause it. The rule is in
[AGENTS.md](../../AGENTS.md#releases-one-click-install-everything-included). Before
publishing, install the package on a clean machine that has no developer tools, check that
`%APPDATA%\Chudware\tools\setup-status.json` says `"state": "ready"` (for the Store version,
some time after the first launch, without a click), and check that no feature asks the user to
install something.

## Credential checks before publication

Preserving development history also preserves old credential-bearing blobs. Revoke
or rotate exposed project credentials **before** publishing source, tags or assets;
deleting a file from the current checkout is not revocation.

- Audit every reachable ref and release source/binary, plus available public issue,
  pull-request and Actions-log content. Record unavailable evidence explicitly.
- Require evidence for the exact credential: an authoritative provider revocation,
  exact-resource deletion, or a supported verification endpoint's explicit rejection.
  A missing token name, scanner `verified=false`, an unsupported token type, or a
  failed network request is not proof. Classify public native OAuth client
  configuration separately from user access/refresh tokens and service credentials.
- Keep raw candidates and provider responses out of logs, commits and reports.
  Use domain-separated fingerprints: a bare hash can itself be a credential
  (Cloudflare R2 secret access keys are derived from API tokens).
- Give replacement deployment credentials only the required permissions, install
  them through the secret store, and exercise the real deployment before claiming
  recovery. Keep GitHub secret scanning and push protection enabled.

## Browser container publication

To build a candidate from the repository root without overwriting a public image tag:

```bash
export CHUDWARE_IMAGE=chudware-selfhost:local
docker compose -f web/compose.yaml up --build -d --wait
```

This builds the complete browser client, native engine, gateway and non-AI
Python workers from the whole repository context using
`web/deploy/container/Dockerfile`. It does not depend on desktop release jobs,
native signing secrets, or downloading the optional agent runtime/SDK. Browser
online Copilot remains unsupported; the image is not a desktop installer.
[The deployment guide](../../web/README.md) covers storage, authentication/TLS,
container isolation requirements and upgrade/rollback.

`self-host.yml` builds on pull requests, `master`, `v*` tags and manual runs
(pull requests and pushes that change only `website/` are skipped).
Before any publication it starts an isolated Compose project, exercises the
complete image, recreates the container with its volumes retained, and reopens
the saved model. A separate `packages: write` job loads that exact tested image;
PR jobs have read-only repository permission and never log in to GHCR.
No additional private checkout or private-repository token is needed.

The public destination is `ghcr.io/chudware-foundation/chudware-web` (Linux x86-64).
Trusted runs in the canonical repository on `master` or a `v*` tag publish
`sha-<full-commit>`. These tags are
immutable by workflow policy. Later runs reuse the published manifest for that
commit, including when advancing `edge`. Keep a deployed digest or commit tag for rollback.
Only pushes to `master`, or a manual run on `master` with `move_edge` explicitly
selected, advance the moving `edge` channel. Tag runs do not advance it; there
is no configured `latest` or `stable` browser channel.

After publication, verify an anonymous pull of the emitted commit reference/digest.
For a new package or fork, its owner must also set the GHCR package's visibility.
A public source checkout or successful authenticated CI push alone does not establish
public image access. Do not advertise a pull command until the anonymous check passes.
Optional owner-operated hosting is arranged through the existing contact
route as project support, not a required license or an implemented checkout.

### Operational and persistence acceptance

The consumer-visible command targets an already-running isolated deployment;
it never starts/stops a daemon or touches unrelated documents, recents or chats:

```bash
python3 -m venv .venv-smoke
.venv-smoke/bin/python -m pip install httpx==0.28.1 websockets==16.1
.venv-smoke/bin/python web/deploy/smoke.py http://127.0.0.1:8300
```

It verifies health, nonempty HTML/JS/WASM/data with MIME/isolation/cache/CSP
headers, hostile Host and HTTP/WebSocket Origin refusal, a real native 10 mm box
build, authorized AICM download, native save/download/reopen, STEP, IGES and BREP
import and the non-AI `parts_list_categories` Python worker. Loading states and asynchronous events
are handled explicitly; a health response or `hello` alone cannot pass it.
It uses one fresh `chudware-smoke-<uuid>` name and closes only its own
documents. The three exchange files are removed as soon as they are read. By default it deletes only that exact unchanged file.

For restart acceptance, explicitly keep its file and a new local receipt:

```bash
.venv-smoke/bin/python web/deploy/smoke.py http://127.0.0.1:8300 \
  --keep --receipt /tmp/chudware-smoke.json
docker compose -f web/compose.yaml down
docker compose -f web/compose.yaml up --no-build -d --force-recreate
.venv-smoke/bin/python web/deploy/smoke.py http://127.0.0.1:8300 \
  --resume /tmp/chudware-smoke.json
```

Do **not** use `down --volumes`: this acceptance checks the retained data,
workspace and engine-state volumes. Resume verifies the saved bytes against
the receipt before reopening and removes the unchanged smoke file on success;
the local receipt can then be removed. `--resume ... --keep` retains it for
another restart. Use a new receipt path for each fresh run. A changed or
unverified file is left untouched and fails acceptance. This operational
command is not a browser-rendering, multi-user security, or complete feature
qualification suite.

## Cutting a native release

The official OMP SDK source archive is pinned by an immutable hash; the omp
runtime itself is not shipped (see the runtime prerequisites below). The Linux and Windows
jobs must succeed and the release signing key must be available, so browser-image
publication must not be routed through this pipeline. The following is the
configured maintainer procedure, not a claim that public installers are available.

1. Make sure `fast-gate` (and `packaging-check`, when the commit's changes ran it) is
   green on the commit, and `macos-build` too if the release should include macOS.
   Do not wait for `linux-gate` and `windows-gate` first: running them before the
   release instead of beside it adds their whole length to it, and
   the release jobs rebuild at the release version (with LTO) and run every core and
   host CTest themselves. To try the whole pipeline first, push a
   [rehearsal tag](#rehearse-a-release).
2. Pick the version. The tag decides what the run publishes, and any other form stops it in
   its first job:

   | Tag | Result |
   |---|---|
   | `v0.4.0` | A **draft** GitHub Release, public once you [publish it](#publish-the-draft) |
   | `v0.4.0-beta.1`, `v0.4.0-rc.1` | A public GitHub prerelease at once, which the updater never offers to users |
   | `v0.4.0-store.1` | The Microsoft Store upload for 0.4.0, as a workflow artifact |
   | `v0.4.0-rehearsal.1` | Nothing public: [a rehearsal](#rehearse-a-release) |

   Only `Chudware-Foundation/Chudware` publishes. In a fork every tag builds at most.
3. Tag the commit and push the tag:

   ```bash
   git tag -a v0.3.0 -m "Chudware 0.3.0"
   git push origin v0.3.0
   ```

   At the same moment, start the checkpoint gates on the same commit, unless they have
   already run there. They cover what the release jobs do not: the Python suites, and on
   Windows the tests themselves (the Windows release job packages even when tests fail):

   ```bash
   gh workflow run linux-gate.yml --ref v0.3.0
   gh workflow run windows-gate.yml --ref v0.3.0
   ```

   While the T14 builds the release, point the Windows gate at another machine with the
   repository variable `WINDOWS_GATE_RUNNER_LABEL` ([CI](CI.md#release-build-machines)).
4. Follow the `release` run under Actions. Nothing is published unless the
   Linux and Windows builds succeed. The publish job first waits for `linux-gate`
   and `windows-gate` on the tagged commit (`packaging/release_gates.py`): it waits
   up to two hours while one is still running, stops if neither a run of it passed
   nor one is running, and fails as well if the gate was never started.
   If a gate failed for a reason unrelated to the release, re-run that gate and then
   the `release` run's failed jobs; only `publish` runs again. When the builds are good
   and the release cannot wait for a fix, run `release.yml` by hand with the tag and
   `skip-checks` ticked (`gh workflow run release.yml -f tag=vX.Y.Z -f skip-checks=true`):
   it builds again, skips the installer checks and does not wait for the gates. Fix what
   failed in the next release. The publish job then
   creates the release with every file and the notes described in
   [Release notes](#release-notes). If the macOS job fails, the release is made without
   `Chudware-<v>-macos-arm64.zip` and `update-macos-arm64.json`, its notes say
   so, and the run ends red.
5. [Publish the draft](#publish-the-draft).

To rebuild a tag that already exists (for example after adding a signing
secret), run the `release` workflow manually and enter the tag. The workflow
refuses to overwrite an existing release, so delete the release or its draft first with
`gh release delete v0.3.0`; the tag itself stays. A published release stops the run in its
first job. A draft stops it only in the last one, after the builds, because the first job's
read-only token cannot see drafts.

To add macOS files to a release published without them, fix the cause on a new
commit and release a new version. If the failure was transient, delete the
release and use "Re-run failed jobs" within three days, while the Linux and
Windows build artifacts are retained: only the macOS job and the publish job
run again.

### Publish the draft

A stable release waits as a draft, so that it can go public together with the Microsoft
Store version. Nobody without write access to the repository can see the draft or download
from it. The website, the updater and `install.sh` all ask GitHub for the latest published
release, so they stay on the previous version.

Look at the draft first (`gh release view v0.4.0`), then make it public:

```bash
gh release edit v0.4.0 --repo Chudware-Foundation/Chudware --draft=false --latest
```

Nothing is rebuilt or signed again: the update manifests already name the public download
addresses, which start to work at that moment, and signatures and attestations belong to the
files, not to the release page. Check from outside with:

```bash
curl -fsSL https://github.com/Chudware-Foundation/Chudware/releases/latest/download/update-linux-x86_64.json
```

The updater and `install.sh` follow at once. The download links on chudware.com keep GitHub's
answer for ten minutes, and a browser may show the old version on that page for ten more.

The version is not a secret while the draft waits. The tag, the attestations and the browser
image `chudware-web:sha-<commit>` are public as soon as the runs make them, and anyone signed
in to GitHub can download the run's artifacts for three days.

### Rehearse a release

A rehearsal tag builds, packages, signs and checks what the stable release would, with the
same build flags and compiler caches, and publishes nothing:

```bash
git tag -a v0.4.0-rehearsal.1 -m "Chudware 0.4.0 rehearsal 1"
git push origin v0.4.0-rehearsal.1
```

It makes no attestations, so nothing is written to Sigstore's public log, and no GitHub
Release. It cannot upload to the Microsoft Store: only a `-store.N` tag builds that package,
and submitting it is always done by hand. `self-host.yml` skips the tag as well, so no browser
image is pushed. Only the attestation steps and the creation of the release are left untried;
`runner-check` tries what attesting needs.

The files stay in the run's artifacts for three days, where anyone signed in to GitHub can
download them: `release-linux`, `release-windows` and `rehearsal-publish` (update manifests,
`SHA256SUMS`, its signature, `install.sh` and the release notes).

`install.sh` always downloads from GitHub Releases. To try it on a Linux machine before
anything is published, let a stand-in `curl` answer from the downloaded artifacts:

```bash
gh run download <run id> --repo Chudware-Foundation/Chudware --dir rehearsal \
  --name release-linux --name rehearsal-publish
mkdir -p stand-in
cat > stand-in/curl <<EOF
#!/bin/sh
out=/dev/stdout
while [ "\$#" -gt 1 ]; do [ "\$1" = -o ] && out="\$2"; shift; done
cat "$PWD"/rehearsal/*/"\${1##*/}" > "\$out"
EOF
chmod +x stand-in/curl
PATH="$PWD/stand-in:$PATH" sh rehearsal/rehearsal-publish/install.sh
```

Delete the tag afterwards (`git push origin --delete v0.4.0-rehearsal.1`), here and in any
checkout that fetched it: a build from source takes its version from the newest tag.

## Release notes

Release pages stay short: most readers want what changed for them and the download.
`packaging/release_notes.py` writes the notes in this order:

1. **Highlights:** the "Release note" line of each pull request in the release
   (`.github/PULL_REQUEST_TEMPLATE.md`), at most six, in merge order. PRs whose note is
   "None" add nothing, so CI, test and refactor PRs stay out.
2. **Downloads and code signing,** written by the publish job, ending with the
   `sha256sum --check --ignore-missing SHA256SUMS` line.
3. **UI changes: before / after,** collapsed: the Markdown images each PR links from a
   `pr-media` commit (AGENTS.md, "Show visible changes"), at most four per PR. Absent when
   no PR in the release links one.
4. **What's changed (N pull requests),** collapsed: GitHub's generated list, followed by the
   "Full Changelog" compare link.

Before tagging, skim the merged PRs' release notes. To change the highlights afterwards,
before or after the draft is published, edit the page: `gh release view <tag> --json body -q .body > notes.md`, edit, then
`gh release edit <tag> --notes-file notes.md`.

## What gets published

| Job | Runner | Assets |
|---|---|---|
| `linux` | `hunter-pc` (self-hosted, `chudware-linux`), `fedora:44` container | `Chudware-<v>-linux-x86_64.AppImage`, `Chudware.amd64.deb`, `Chudware.x86_64.rpm`, `Chudware-<v>-linux-x86_64.cdx.json` |
| `linux-distros` | `ubuntu-24.04` | none: installs each Linux package on clean Arch, Ubuntu and Fedora containers and builds a part over MCP and in the app window, reads it back from STEP, IGES and BREP and checks that the geometry helper did the reading, checks that the Parts Library finds the packaged browser, then starts the copilot 22 times with a chat each time (`packaging/linux/smoke_distros.sh`); `publish` waits for it |
| `windows` | the owner's Windows machine (self-hosted, `chudware-windows`, or `WINDOWS_RUNNER_LABEL`), or `windows-2025` once [SignPath signing](SIGNING.md) is on | `Chudware-Setup-<v>-x86_64.exe` (Inno Setup), `Chudware-<v>-x86_64.msi` (WiX), `Chudware-<v>-windows-x86_64.cdx.json` |
| `windows-installers` | `windows-2025` | none: installs Setup.exe (clicked through, silent, and for a user name with a space) and the MSI on clean machines, checks that setup finished before the installer did, starts and uses the app, starts the copilot 22 times with a chat each time (`packaging/smoke_copilot.py`), and uninstalls it (`packaging/windows/check_installer.ps1`, `installer-check.yml`); `publish` waits for it. Runs for every release; the repository variable `RELEASE_INSTALLER_CHECKS` can limit it to releases that changed the installers (`auto`) or turn it off (`never`) |
| `macos` (skipped unless the repository variable `CHUDWARE_RELEASE_MACOS` is `true`; the macOS build is untested) | `macos-15` (Apple silicon) | `Chudware-<v>-macos-arm64.zip` |
| `publish` | `ubuntu-24.04`; waits for `linux-gate` and `windows-gate` on the commit | `update-linux-x86_64.json`, `update-windows-x86_64.json`, `update-macos-arm64.json` (when the macOS job succeeded), `install.sh` (copied from `packaging/linux/install.sh`), `SHA256SUMS`, `SHA256SUMS.sig` |

Package versions for prereleases follow each format's rules; `packaging/artifact_names.py`
is the single source of those names. Each platform job:

1. builds the core and host with `CHUDWARE_DEVELOPER_BUILD=OFF`, link-time
   optimization and `CHUDWARE_VERSION_OVERRIDE=<v>`, against the pinned CEF SDK
   on Linux and Windows (the macOS host has no CEF backend; Store tags build the Windows
   host with [WebView2](../design/webview2.md) instead);
2. on Linux and macOS, runs the core and host test suites through
   `scripts/run_release_ctest.py` (the Windows job builds only the programs it ships, and
   the Windows gate runs its suites on the tagged commit). The
   tests that build fillets are disabled here: a release build rounds edges only in the
   geometry helper listed in the signed manifest, which a build tree lacks. The gates run
   those tests, and the finished packages must round an edge: Windows with
   `packaging/smoke_sidecars.py`, Linux in the `linux-distros` job;
3. stages the payload (host, engine, `chudware-hostd`, the `chudware-worker` and
   `chudware-mcp` sidecars with the Python runtime they embed
   (`packaging/stage_python_runtime.py`) and the trusted OMP extension; the Python packages
   come from PyPI by the hashes in `packaging/requirements-runtime.lock`, see below),
   writes `payload-manifest.v1.json` and signs it with the release key;
4. seals the payload into the platform package and verifies the result: every
   library resolves inside the bundle, `chudware-hostd --status` reports the
   release version, and the signed payload manifest matches the extracted bytes.

`chudware-hostd` verifies the same payload manifest at startup, so a modified
installation is detected even outside the updater. The GUI verifies it as well, on its
own thread once the window is up and the daemon connection has settled (two seconds
after the first frame at the latest), so the hashing no longer sits in front of the
window. Until that check has passed the GUI starts no worker of its own, loads no
in-process engine, starts no bundled browser and applies no staged update; command-line
modes still verify before they do anything. A failed check ends the process with exit
code 78, on Windows after a dialog that says the installation is damaged.

### Parts lists

Each platform job also writes a CycloneDX 1.6 parts list (SBOM) with
`packaging/generate_sbom.py`, from the finished payload: the Python packages in the bundled
runtime, the runtime itself, the native libraries with the files that belong to them, and on
Linux the Fedora source packages of the bundled system libraries. The helper programs setup
downloads and the Copilot runtime are listed with scope `optional`, because they are not in the
package. `SHA256SUMS` covers the lists like every other file.

Versions and licences of native code are kept in `packaging/native_components.json`, tied to the
commit or SHA-256 the build pins. A pin that changes without it fails `scripts/check.py`.

To see the list for an installed copy:

```bash
python packaging/generate_sbom.py --payload <installation folder> --platform windows-x86_64 --version <v> --out sbom.json
```

### Build attestations

The `linux` and `windows` jobs attest every file they upload with `actions/attest`: a signed
statement (SLSA provenance) of the commit, workflow and run that made it. The signing
certificate is issued to the run itself, so there is no key to keep. The jobs that build have
`id-token: write` and `attestations: write` for this and nothing else has. `publish` checks each
file with `gh attestation verify` before it creates the release.

- The build machines must reach `fulcio.sigstore.dev`, `rekor.sigstore.dev` and
  `tuf-repo-cdn.sigstore.dev` over HTTPS. `runner-check` tries that, and the token, without
  attesting anything.
- An attestation is public and permanent as soon as the job makes it, even if the release is
  never published. A [rehearsal](#rehearse-a-release) makes none.
- A release started by hand with `workflow_dispatch` is attested as built from the branch it was
  started on, not from the tag. Push the tag instead when the origin matters.
- The macOS job does not attest its zip.

[Check a download](ENTERPRISE_DEPLOYMENT.md#check-a-download) is the administrator's side.

### Python packages

`requirements.txt` and the `packaging/requirements-*.txt` files say what Chudware asks for.
`packaging/requirements-runtime.lock` (what ships) and `packaging/requirements-tools.lock`
(what the build runs) say exactly what it gets: one version of every package, direct or not,
with its SHA-256 hashes. The Linux and Windows jobs install with `--require-hashes` and take
wheels only; the one source archive, `omp-rpc`, is pinned by hash in `requirements.txt` and
built with the locked setuptools.

After changing a requirement, write the locks again and commit them with it:

```bash
python packaging/python_lock.py update            # needs uv; keeps every other version
python packaging/python_lock.py update --upgrade  # moves everything the requirements allow
```

`scripts/check.py` fails when a lock is out of date.

## Update manifests

The updater fetches

```text
https://github.com/Chudware-Foundation/Chudware/releases/latest/download/update-<platform>-<arch>.json
```

where `<platform>` is `linux`, `windows` or `macos` and `<arch>` is `x86_64` or
`arm64`. GitHub resolves `latest` to the newest published release that is not a
draft or prerelease and redirects to the asset; the updater follows the
redirect over HTTPS. `CHUDWARE_UPDATE_MANIFEST_URL` overrides the URL, which is
how a prerelease is tested before it is promoted.

Each manifest is written by `packaging/github_release_manifest.py`:

```json
{
  "version": "0.3.0",
  "platform": "linux",
  "arch": "x86_64",
  "key_id": "release-ci-v1",
  "sha256": "<64 lowercase hex characters>",
  "size": 412345678,
  "signature": "<base64 Ed25519 signature>",
  "notes_url": "https://github.com/Chudware-Foundation/Chudware/releases/tag/v0.3.0",
  "url": "https://github.com/Chudware-Foundation/Chudware/releases/download/v0.3.0/Chudware-0.3.0-linux-x86_64.AppImage"
}
```

The signature covers the NUL-separated preimage

```text
chudware-artifact-v1 \0 key_id \0 version \0 platform \0 arch \0 sha256
```

The updater accepts a manifest only if `key_id` names a key compiled into
`core/security/release_keys.h`, the signature verifies, and `platform` and
`arch` match the running build. It then downloads `url`, checks `size` and
`sha256`, verifies the payload manifest inside the downloaded package, and only
then stages the update. Updates remain optional: an old or missing manifest and
offline operation do not disable the application. Published manifests contain
no minimum supported version, and the release workflow has no enforced upgrade
floor. Current clients also ignore any `min_supported` field in historical
manifests. Updates are not a license check or support deadline.

### How an update reaches the user

1. The app downloads in the background. A download that is cut off, or that the user closes
   the app on, continues where it stopped, and an update that is already staged is not
   downloaded again.
2. A dialog offers **Restart to update** as soon as the user pauses and no agent run is active.
   After **Later**, an **Update** button stays in the title bar, and the status bar keeps its
   notice. Restarting quits through the usual save prompts, installs, and reopens the app with
   the document that was in front. Otherwise the update installs the next time the app starts.
3. On Windows `chudware-update-helper.exe` installs it. It shows one small "Updating Chudware"
   window from the moment the app closes until it opens again, and runs `Setup.exe` with
   `/VERYSILENT`, so the setup wizard never appears. It checks the SHA-256 of `Setup.exe` again
   and keeps the file open, so it cannot change before or during the install. It keeps the old
   version as hard links
   and puts it back if the install or its verification fails. A launch during the install
   exits; the helper opens the app. Linux replaces the AppImage and restarts in place.
4. After a failed install the old version opens again and offers a retry. It does not repeat
   the install at every start.

The helper is the one from the **installed** version, so a change to it is first seen when
updating from the release that ships it.

### Checking a published release

```bash
sha256sum --check --ignore-missing SHA256SUMS
```

[SIGNING.md](SIGNING.md#linux) has the OpenSSL command that checks `SHA256SUMS` itself against
`SHA256SUMS.sig`.

To exercise the real update path against a published release from a host
build tree, use a published manifest URL, an older current version, and a
dedicated disposable directory. The test deletes that directory before staging:

```bash
cmake --build host/build-linux --target test_updater
host/build-linux/bin/test_updater --live \
  "<published-update-manifest-url>" "<older-version>" "<disposable-directory>"
```

It downloads the artifact, runs every verification gate and stages the update
without touching the running application.

## Release key handling

Payload and update manifests are signed with the Ed25519 key `release-ci-v1`.
Its private seed lives only in the `CHUDWARE_RELEASE_SIGNING_KEY` repository
secret; its public half is compiled into `core/security/release_keys.h` and
listed in `RELEASE_PUBLIC_KEYS` in `packaging/github_release_manifest.py`. The signing tools check the seed against
that public key before they sign, so a wrong or rotated secret fails the
release instead of producing manifests no client can verify. Never commit the
seed or pass it on a command line.

Rotating the key is a client migration: add the new public key to
`core/security/release_keys.h` and `packaging/github_release_manifest.py`, ship a release
signed with the old key, and switch the secret and `CHUDWARE_RELEASE_KEY_ID` in
`release.yml` only after that release has been out long enough for users to
update. [SIGNING.md](SIGNING.md) covers generating a key.

## Versioning

`core/cmake/ChudwareVersion.cmake` derives the version from
`git describe --tags`. Release builds override it:

```bash
cmake --preset linux-core -DCHUDWARE_VERSION_OVERRIDE=0.3.0
# -- Chudware version 0.3.0 (<commit>, <date>, dirty=0)
```

The value must match `^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?$` or configure
fails. The full string, prerelease included, is used for artifact names and
manifests; CMake's `project(VERSION ...)` receives only the numeric triple.

## Native agent runtime prerequisites

Native bundles do not ship Oh My Pi (`omp`). The installed app uses the user's official
`omp`, installs the latest stable release from omp's build service when it is missing, and
keeps it current with `omp update` (`services/agent/omp_runtime.py`, which also sets the
oldest supported release). Packaging needs no omp binary; only the trusted
`omp_extension.ts` and the prompt templates are staged. The `omp-rpc` SDK source archive
stays immutable and hash-pinned in `requirements.txt`. The scheduled `omp-compat` workflow
runs the CAD extension against the latest official omp every day.
The native publisher also requires each platform's payload and OS-signing credentials
and tools documented in [SIGNING.md](SIGNING.md) and the platform packaging guides.
