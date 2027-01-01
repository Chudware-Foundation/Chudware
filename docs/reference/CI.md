# Continuous integration

All workflows live in `.github/workflows/` and run on GitHub-hosted runners, except
the `linux` and `windows` jobs of `release.yml` (see
[Release build machines](#release-build-machines)).
Heavy native Linux jobs run in a `fedora:44` container because the core needs
OCCT 7.9.x, which Fedora packages as `opencascade-devel`;
`.github/scripts/install-fedora-deps.sh` lists their system packages and leaves
mirrors that send less than 200 KB/s for the next one. The
independent self-host workflow uses the Docker-capable Ubuntu runner to build
the complete application image through its own Fedora-based Dockerfile.

## Workflows

| Workflow | Trigger | What it does |
|---|---|---|
| `fast-gate.yml` | Every pull request, push to `master`, manual | Runs `scripts/check.py` (source-level audits) on Linux and Windows with the audit packages pinned in `requirements.txt`. |
| `parts-performance.yml` | Mondays at 05:17 UTC, manual | Compares Parts Library startup, offline search and relevance with the revision from a week earlier on the same hosted runner. See [Parts Library performance](#parts-library-performance). |
| `linux-gate.yml` | Manual, at a checkpoint and with each release tag | Runs the strict Linux gate in Fedora 44, as four jobs side by side (`core`, `python`, `mcp` and `app`, the parts of `CHUDWARE_GATE_PART` in `scripts/gate.sh`). It builds the core and host GUI with the pinned CEF SDK, checks CTest labels, runs core CTest by suite, the service suites, modeling battery and smokes, then host GUI CTest and gateway, demo and deployment pytest. |
| `windows-gate.yml` | Manual, at a checkpoint and with each release tag | Builds `windows-occt` without LTO and the GUI with CEF and WebView2. Runs all native tests and the Python files of every suite, and calls `packaging-check.yml`. |
| `packaging-check.yml` | Pull requests and pushes to `master` that change `packaging/`, `services/installer/`, `build.bat` or `release.yml`; called by `windows-gate.yml`; manual | A few minutes on hosted runners: the packaging scripts' tests (`pytest packaging`) on Linux, which build real `.deb` and `.rpm` files from a fixture AppDir, and on Windows, and `Setup.exe`, the MSI and the Store package compiled around fixtures. Catches release-packaging breakage on the pull request instead of two hours into a release. |
| `macos-build.yml` | Push to `master` touching native code, manual | Builds the `macos-arm64` core preset and the host GUI (no CEF) and runs both CTest trees. Uploads nothing. |
| `site-build.yml` | Changes under `website/` | Builds the static site. On pushes to `master` it also deploys `website/dist` to the `chudware-site` Cloudflare Pages project; pull requests only build. |
| `release.yml` | Push of a `v*` tag, manual for an existing tag | Builds and signs a release: a draft GitHub Release for `vA.B.C`, a prerelease for `-beta.N` and `-rc.N`, only artifacts for `-store.N` and `-rehearsal.N`. The notes have highlights from the PRs' release notes and the PR list and UI screenshots folded away ([Release notes](RELEASING.md#release-notes)). See [RELEASING.md](RELEASING.md). |
| `runner-check.yml` | Manual, before tagging a release | A few minutes: runs one short job on each self-hosted machine a release or gate would use (`chudware-linux` in the release's `fedora:44` container, `WINDOWS_RUNNER_LABEL`, `WINDOWS_GATE_RUNNER_LABEL`), and reports its CPUs, memory, free disk and compiler cache. The release machines also check that they can ask for a [build attestation](RELEASING.md#build-attestations), without making one. A stale job-started hook, an offline runner, a full disk or a lost cache fails or warns here, not hours into a release. |
| `store-check.yml` | Called by `release.yml` for `v*-store.N` tags, manual for an existing run | Installs a signed copy of the `microsoft-store-msix` artifact on a clean `windows-2025` machine, starts it, checks that the first start downloads and sets up the copilot runtime and every helper program by itself (about 3 GB, 11.4 GB on disk; a user can pause it from the status bar), uninstalls it, and runs the Windows App Certification Kit. With `update-from`, it instead updates an installed earlier package in place and starts the new version. |
| `installer-check.yml` | Called by `release.yml` when the installers changed since the last published release (`RELEASE_INSTALLER_CHECKS`: `auto`, `always` or `never`); manual, for a release run with a `release-windows` artifact | Clicks through `Setup.exe` (also as a standard user whose name has a space) and installs the MSI on clean `windows-2025` machines. Checks that the copilot runtime and every helper program are set up before the installer finishes, that the app and its engine start, that the installed programs build a part and run a solver, and that uninstalling removes the app. A silent `Setup.exe`, which the in-app updater uses, must leave the helper programs to the app, which must start on them. |
| `self-host.yml` | Push to `master` that changes the deployment (`web/`), the daemon or worker the image starts, or what it installs; push of a `v*` tag excluding `v*-store.*` and `v*-rehearsal.*`; manual | Builds the complete Linux x86-64 browser/native-engine image from the repository root via `web/compose.yaml`, runs the operational smoke including a non-AI Python worker, recreates with retained volumes and verifies the saved file. Trusted canonical-repository runs may publish that exact tested image to GHCR. Independent of native signing/all-platform jobs and optional agent downloads. |

The Windows jobs build the core independently. The Python job builds the runtime
without the native test targets. The native job runs all CTests once. A local
`--suite` run still covers both CTest and pytest by default.
The native gates omit release packaging and signing. `release.yml` runs every
core and host CTest on each platform before it packages, which is the same
set of tests the platform's gate runs. A release tag starts the Linux and Windows
gates on the same commit, and the release's `publish` job waits for their result
([RELEASING.md](RELEASING.md#cutting-a-native-release)); on Windows a tag still
packages with failing tests, so the Windows gate is what stops it from publishing.

### Parts Library performance

The run summary links the two revisions. Both use the current benchmark's
20 queries, the same Python and PyYAML versions and only the bundled catalogs.
The job checks out the Python services without building the native engine.
For a local comparison with another clean source tree, run
`python scripts/parts_bench.py --compare /path/to/base` with PyYAML installed.
Add `--json` for all measured samples and per-query ranks.

One untimed pass per tree warms the filesystem and bytecode caches. Four
measured pairs alternate order. Each process builds a fresh private index,
then loads it from disk. A missing cache hit, empty index or search exception
fails the run. The summary marks median increases of at least 20% and 1 ms
for review. Check catalog size, hits and mean reciprocal rank (MRR) alongside
timings, and repeat any suspected slowdown before drawing conclusions.

### Checkpoints

The Linux gate, the Windows gate and the browser image no longer run on each push or
pull request. With dozens of branches in flight a run per push kept every hosted runner
busy, and a release tag waited an hour or more for a machine. Only `fast-gate`
(`scripts/check.py`) and `commit-identity` run on every push and pull request.

The full gates run together at a checkpoint: with a release tag, on the tagged commit,
or whenever a batch of merged work should be checked.

```bash
gh workflow run linux-gate.yml --ref master
gh workflow run windows-gate.yml --ref master
gh workflow run self-host.yml --ref master
```

`--ref <branch>` runs them on a branch. Failures from a checkpoint are fixed as a batch,
then the checkpoint is run again. Between checkpoints, test a change locally with the
suite for its area (`scripts/testbox.py --suite <name>`).

On Windows a release tag builds only the programs it ships and runs no test suites: with
LTO each test program is a slow link of its own, and the Windows gate runs the suites on
the tagged commit before publish. The Linux leg still requires passing tests, because its
signed release evidence records them.

Strict mode makes `gate.sh` fail instead of skipping when a toolchain is missing.
The Linux workflow sets `CHUDWARE_RUN_MODELING=full` to run the modeling
battery against the OCCT engine. An unavailable engine fails this stage.
The Linux gate runs the gateway, demo and deployment suites in a separate
virtual environment. Those services require Linux file and process APIs.
Windows named suites exercise hostd over named pipes with private application
data per scratch daemon. The Unix socket worker double and POSIX signal tests
run on Linux.
GitHub Actions satisfies the test isolation guard; local test runs use testbox.

Native builds ask Ninja to finish independent targets after a compiler failure
(`-k 0`), so one clean-runner log reports the independent failures instead of
revealing them one at a time. The build still exits unsuccessfully and tests
are not run against incomplete output. In `windows-gate.yml` and
`macos-build.yml` a failed test step does not stop the later test steps whose
build succeeded, so one run reports every failing tree.

The Linux gate and release containers use an init process to reap
orphaned subprocesses after timeout/cancellation checks. The shared
`.github/scripts/prepare-linux-ci.sh` gives them private `HOME`, `XDG_DATA_HOME`
and `TMPDIR` directories beneath root-owned `/tmp`, not the runner's shared
mounts: firmware storage validates ownership and permissions of every ancestor.
Git trusts only the exact checkout through the disposable container's system
configuration, established before version metadata is generated. That trust
survives pytest's deliberate `HOME` isolation; checkout's temporary global
configuration does not. All Fedora profiles install the OpenSSL command-line
tool required by the updater HTTPS regression fixture; its libraries alone
are insufficient. The `gate` profile also installs the RPM and Debian inspection
tools exercised by the packaging suite.

### Test parallelism

The Linux gate is as slow as the longest of its four parts, so `scripts/gate.sh`
deals the work out by measured time: `core` runs the `mesh_fea` CTest suite, `app`
all other CTest suites beside the host GUI, and `python` and `mcp` half of the MCP
test files and one file of long solves each, with the other Python tests shared
out between them. Those two build only the engine, the daemon, the shape worker and two
programs the tests call, because more than half of the core's compile time is C++ test
programs. Move a stage when one part becomes much longer than the others.

The Linux gate sets `CTEST_PARALLEL_LEVEL` to the runner's available CPU
count for `gate.sh`, matching the existing pytest worker count. The gate
still runs one suite at a time. The WebAssembly build is a second job in the
same workflow, with its own compiler cache, so it does not hold up the tests.
CTest can overlap independent tests within
each suite and respects `RUN_SERIAL`.

On hosted Windows runners, the native and Python jobs run in parallel.
The native job builds every core target and runs the full CTest inventory.
The Python job builds only the engine DLL, hostd and shape worker. It runs
`scripts/test_lite.py --python-only` with every suite.

With `WINDOWS_GATE_SELF_HOSTED=true`, the runner labelled
`chudware-windows-gate` (or `WINDOWS_GATE_RUNNER_LABEL`) runs the Python suites in the native job using
the same checkout, dependencies and runtime. If the core built successfully,
a GUI or CTest failure still leaves the Python step eligible to run.
The installer job stays on a hosted runner.

Windows core CTest and pytest use one worker per four logical processors, from
two (hosted runners) to six (the self-hosted gate machine). CTest respects
`RUN_SERIAL`. The gate pins the same pytest-xdist and execnet versions as Linux.
Each file stays on one worker, with private daemons for MCP tests.
Single files run in-process.

### Compiler cache

The core and host CMake projects compile through ccache whenever it is
installed (`core/cmake/Ccache.cmake`); MSVC targets use `/Z7`, not `/Zi`, so
their objects are cacheable. `linux-gate.yml` restores the newest
`linux-gate-ccache-*` entry (ccache plus Emscripten's `EM_CACHE`) before the
gate. Only the `app` part on `master` saves a new archive, including after a failed gate.
Pull requests reuse the shared cache and recompile their own changes on
subsequent pushes. This leaves more space for both platforms' shared caches.
The older that archive, the more every run compiles: the core took 5 to 13
minutes with one from the same day and 14 to 24 minutes with one five days old.
A run on `master` after a batch of merges renews it.

Hosted Windows builds restore `windows-gate-ccache-*` through
`.github/actions/windows-core-build`. Only the hosted native job on `master`
saves a new archive, including after a build failure. Self-hosted Windows
gates and releases use the same pinned ccache tool and persistent 12 GB cache
in the runner account's local profile. Different compiler flags, including
LTO, still produce separate objects.

Releases get their hits only on the owner's machines. GitHub scopes an Actions
cache to the ref that saved it, and a tag sees only its own entries and
`master`'s, so a hosted release job always compiles from scratch: it has no
cache of its own and cannot use a gate's, because the gates compile with
`CHUDWARE_DEVELOPER_BUILD=ON`, a definition every object hashes. On `hunter-pc`
the Linux job keeps its cache in the runner's tool directory, which survives
between jobs (its temp directory does not); `thinkpad-t14` and `yakub-pc` keep
theirs in the runner account's profile. The release version reaches only the generated `chudware_version.h`
and the Windows version resources, so a second release on the same machine
recompiles just the few files that include that header.

### Pinned Git dependencies

The core and host configure fetch Eigen, openNURBS and the other source
dependencies by full commit (`core/cmake/PinnedGitSource.cmake`) and check the
commit and every object before use. Each clone is made in a `.partial` directory
and moved into place once Git can read all of it. A fetch that fails or arrives
damaged is thrown away and repeated, three times in all, then the configure fails.
The fetches turn off Git's background maintenance, which repacks a new clone while
the check reads it.

### ONNX Runtime archive

The core configure downloads a prebuilt ONNX Runtime archive from GitHub
Releases through FetchContent in the pinned Polyhedral-FEA source. A failed
download fails every Linux and Windows native job at configure. The
`.github/actions/seed-onnxruntime` action, used by `linux-gate.yml`,
`windows-gate.yml` and the Linux and Windows jobs of `release.yml`, keeps the
archive in the Actions cache (downloading it with retries on a miss) and copies
it into the build tree's FetchContent download directory before configure.
CMake still checks the file against the pinned `URL_HASH` and downloads it
itself when the file is absent or does not match, so the action cannot change
what is built. Its version and hashes must follow the Polyhedral-FEA pin; a
stale value only loses the cache. The cache entry is dropped after seven days
without a run. A self-hosted runner keeps the archive beside its checkout and
uses that copy, after checking its SHA-256, without asking the Actions cache.
The self-host image build downloads the archive inside `docker build` and is not
covered.

## Secrets and variables

Pull-request workflows use no secrets. Pull requests from forks run with a
read-only token and cannot reach any of the values below.

| Name | Kind | Used by | Purpose |
|---|---|---|---|
| `CHUDWARE_RELEASE_SIGNING_KEY` | Secret (required for releases) | `release.yml` | Base64 32-byte Ed25519 seed of release key `release-ci-v1`. Signs payload manifests and update manifests. `release.yml` also accepts the same seed under its earlier name, `CHUDWARE_RELEASE_CI_KEY`. |
| `CHUDWARE_RELEASE_PQ_SIGNING_KEY` | Secret (required for releases) | `release.yml` publish job | Base64 32-byte FIPS 204 seed of ML-DSA-65 release key `release-ci-mldsa65-v1`. Adds the post-quantum half of the hybrid update-manifest signature. Required since `core/security/release_pq_keys.h` lists the production key; the publish job fails without it ([SIGNING.md](SIGNING.md#ml-dsa-65-hybrid-update-signatures)). |
| `CHUDWARE_WINDOWS_CERTIFICATE`, `CHUDWARE_WINDOWS_CERTIFICATE_PASSWORD` | Secrets (optional) | `release.yml` | Base64 PFX and its password for Authenticode signing of the installer and MSI. |
| `MS_STORE_PACKAGE_NAME`, `MS_STORE_PUBLISHER`, `MS_STORE_PUBLISHER_DISPLAY_NAME` | Variables (optional) | `release.yml` | Partner Center [product identity](PACKAGING_WINDOWS.md#microsoft-store-releases). Required by `v*-store.N` tags, which build the MSIX upload artifact. |
| `CHUDWARE_MACOS_CERTIFICATE`, `CHUDWARE_MACOS_CERTIFICATE_PASSWORD` | Secrets (optional) | `release.yml` | Base64 `.p12` with a Developer ID Application identity, and its password. |
| `CHUDWARE_NOTARY_APPLE_ID`, `CHUDWARE_NOTARY_TEAM_ID`, `CHUDWARE_NOTARY_PASSWORD` | Secrets (optional) | `release.yml` | Apple ID, team ID and app-specific password for notarization. |
| `CLOUDFLARE_API_TOKEN`, `CLOUDFLARE_ACCOUNT_ID` | Secrets | `site-build.yml` | Cloudflare Pages deployment of chudware.com. |

[SIGNING.md](SIGNING.md) explains how to create each signing value.

### Browser image permissions and publication

`self-host.yml` needs no additional secrets, private-runtime checkout or private
dependency token. Its build job has only `contents: read`; checkout credentials
are not persisted into the build context. Pull requests build and smoke only.
The complete image is transferred as a short-lived Actions artifact after
HTTP/assets/security/native CAD/Python-worker and recreation-persistence smoke
passes. The publication job does not rebuild or execute repository scripts.
Only that job has `packages: write`, uses the run's `GITHUB_TOKEN` for GHCR, and
logs out afterward. It runs only in `Chudware-Foundation/Chudware` on `master` or `v*`
tags; manual runs on other branches cannot publish.

The configured package destination is `ghcr.io/chudware-foundation/chudware-web`, not an
assertion that a public image already exists. Publication emits immutable
`sha-<full-commit>` tags. Publication is serialized across refs. Only a missing
manifest (registry `MANIFEST_UNKNOWN` or `NAME_UNKNOWN` with HTTP 404)
permits a push. A tag run, branch run or rerun that finds
the commit already published reuses it. Authentication, lookup, push and digest
errors fail the job. Promotion copies the exact registry manifest so differing
rebuilds cannot change its digest. Only `master` pushes or explicit manual
`move_edge` runs on `master`
advance the supported moving `edge` channel. Tags never advance it; no
`latest`/`stable` channel is configured. No public-release, desktop-signing or
native-runtime job is a prerequisite.

Package visibility and anonymous pulls must be enabled and verified by the owner
after a real publication. Public MIT source at https://github.com/Chudware-Foundation/Chudware
or an authenticated push does not establish public image access. See
[RELEASING.md](RELEASING.md) for publication prerequisites and native runtime
requirements. Native payload/update signing remains unchanged.

## Reproducing a job locally

Source audits (any OS, Python 3.14):

```bash
python3 -m pip install -r requirements.txt
python3 scripts/check.py
```

Run the full Linux gate in a private testbox snapshot:

```bash
scripts/testbox.py --gate
```

See [Running tests](../../.github/CONTRIBUTING.md#running-tests) for host selection and
suite runs. The testbox image and available SDKs can differ from CI: CI also
installs emsdk 6.0.3 and the CEF SDK and enables strict mode. Missing toolchains
can therefore cause local gate stages to skip rather than reproduce CI exactly.

The live contact-FEA checks wait for terminal job results before asserting convergence,
material identity, and load transfer. A `wait_job` timeout ends only that wait, not the
solve, so these checks continue waiting instead of treating a still-running job as a
failed physical result. Interrupting a check cancels only its own unfinished job.

Native builds use the CMake presets. `release.yml` builds `linux-core`,
`windows-gate.yml` and `release.yml` build `windows-occt`, and `macos-build.yml`
and `release.yml` build `macos-arm64`:

```bash
cmake --preset linux-core && cmake --build --preset linux-core -- -k 0
```

On Windows, use `windows-occt` from a Visual Studio x64 developer prompt after
`scripts\setup_windows_links.ps1`; on Apple silicon, `brew install ninja opencascade`
and use `macos-arm64`. CI runs native-platform tests on its GitHub Actions runners;
local isolated suite runs use testbox.

The gates build Windows without LTO; only `release.yml` links the Windows engine
with LTO, on the owner's build machine. The Windows and Linux jobs stage the Python
sidecars themselves, in a minute or two: the pinned CPython runtime with the packages
installed and Chudware's modules as bytecode (`packaging/stage_python_runtime.py`).
Microsoft Store tags (`v*-store.N`) build the same way on the same machine, so they share
its compiler cache, and `store-check.yml` then tests the package on a clean `windows-2025`.

## Release build machines

Release builds run on GitHub-hosted runners by default: Windows on `windows-2025` without
LTO, and Linux on `ubuntu-24.04` in the `fedora:44`
container. With the repository variable `RELEASE_RUNNERS=self-hosted` they run on the owner's
own machines instead, Windows with LTO:
`hunter-pc` (Fedora, runner label `chudware-linux`, user `chudci`, rootless podman for
the `fedora:44` container, run `--privileged` so the SCAD tests' bubblewrap can mount
`/proc`) and `yakub-pc` and `thinkpad-t14` (Windows, label `chudware-windows`, each a Windows
service running as the standard local user `chudci`, hidden from the sign-in screen).
GitHub gives no idle runner priority over another, so the repository variable
`WINDOWS_RUNNER_LABEL` can send the Windows jobs to one machine by its own label instead
(`chudware-windows-t14` for `thinkpad-t14`); unset, either one takes them. The Windows service
must not run as LocalSystem: its profile sits under `C:\Windows`, which the firmware
private-storage check refuses, and the SCAD AppContainer sandbox fails under it.
`RELEASE_RUNNERS=windows` moves only the Windows jobs to the owner's machine and leaves Linux on
`ubuntu-24.04`. The Windows gate has its own
runner switch and label: with `WINDOWS_GATE_SELF_HOSTED=true` it runs on the runner labelled
`chudware-windows-gate` (`thinkpad-t14-gate`, a second runner on the same T14 as
`thinkpad-t14`), or on the label in the repository variable `WINDOWS_GATE_RUNNER_LABEL`.
A release tag starts the Windows gate while the release builds, and on one machine the two
split its CPU. While `WINDOWS_RUNNER_LABEL=chudware-windows-t14` sends releases to the T14,
set `WINDOWS_GATE_RUNNER_LABEL` to a label only `yakub-pc` carries to run the gate there.
Not `chudware-windows`: `thinkpad-t14` carries it too, and a gate that takes that runner
first holds the release's Windows job until the gate finishes. `yakub-pc` needs its own
label for this (for example `chudware-windows-yakub`, added with the runner's
`config.cmd` or in the repository's runner settings). Forks stay on GitHub-hosted runners.

For self-hosted Windows gates and releases, `.github/actions/windows-local-tools`
uses an installed 64-bit CPython 3.14 when available. Otherwise it checks the
SHA-256 of the standalone build in `packaging/python-runtime.lock.json` and
unpacks it under the job's temporary directory. Both paths create a fresh
virtual environment without a machine-wide install.
The runner always mounts `/var/run/docker.sock` into job containers, so `hunter-pc`
links `/run/docker.sock` to `chudci`'s podman socket
(`/etc/tmpfiles.d/chudware-runner-docker-sock.conf`), and its `_work` directory carries
the `container_file_t` SELinux label.

The repository is public, and a fork's pull request runs its own copy of the workflow
files, so it could name these labels. Each runner therefore runs a job-started hook
(`ACTIONS_RUNNER_HOOK_JOB_STARTED`; `/usr/local/libexec/chudware-runner-gate.sh` and
`C:\Program Files\chudware-runner\gate.ps1`, writable only by root/administrators)
that fails every job unless the repository is `Chudware-Foundation/Chudware`, the event is
`push` or `workflow_dispatch`, the ref is `master` or a `v*` tag and the actor is
`Hunter-124`. GitHub's own setting additionally holds every outside contributor's
workflow run for approval.

Eigen is consumed as pinned headers through `Eigen3::Eigen`, without configuring
its unused BLAS/LAPACK implementations. This avoids probing an unrelated MinGW
Fortran compiler in an MSVC build and does not change the application's system
BLAS/CHOLMOD acceleration.

Apple SDKs without floating-point `std::from_chars` use the existing
locale-independent numeric reader for SAT imports, with a bounded input view
rather than a token-string copy. Native parser tests cover decimal points,
exponents, partial input and exact token boundaries. Geometry identifiers avoid
the Windows SDK's `near` macro; the public JSON `near` selection hint is unchanged.
Constraint diagnostic closures explicitly capture their inputs for MSVC. Native
test variables must not shadow C functions used by assertion macros: on Darwin,
doctest calls `raise(SIGTRAP)`.

The native regressions also cover canonical private temporary roots on Darwin
without relaxing document-controlled symlink rejection, explicit singleton JSON
arrays, and one initialization owner for policy state shared by C++17/C++20 code.
Worker checks retain fast-child completion, crash and timeout containment; TCP
checks retain final bytes across expired deadlines and per-poll byte limits.
Rendering checks require opaque faces to cover shared triangle edges without
revealing an opposite face's finish.

Managed PolyMesh sources receive an authenticated, idempotent constant-sizing
grid correction during configure. Hashes authenticate the pinned original or exact
corrected source after normalizing Git's LF/CRLF checkout line endings; explicit
developer source overrides are never modified.
The meshing regressions require positive-quality two-body geometry for interface
sizes equal to or coarser than the background, not a particular error message.

### Complete self-host image

From the repository root, using a fresh isolated Compose project:

```bash
export COMPOSE_PROJECT_NAME=chudware-acceptance
export CHUDWARE_IMAGE=chudware-selfhost:acceptance
docker compose -f web/compose.yaml up --build -d
python3 -m venv .venv-smoke
.venv-smoke/bin/python -m pip install httpx==0.28.1 websockets==16.1
.venv-smoke/bin/python web/deploy/smoke.py http://127.0.0.1:8300 \
  --keep --receipt /tmp/chudware-smoke.json
docker compose -f web/compose.yaml down
docker compose -f web/compose.yaml up --no-build -d --force-recreate
.venv-smoke/bin/python web/deploy/smoke.py http://127.0.0.1:8300 \
  --resume /tmp/chudware-smoke.json
```

Choose an unused receipt path and port/deployment; do not run against an open
user session. The smoke creates one UUID-named `.step+`, verifies its hash
after recreation, reopens native geometry/mesh and checks the general Python
worker. It closes only its own documents and deletes only its exact unchanged
saved file on the resume run; no recents/chat rewrites or workspace-wide
deletions occur. The receipt remains local. Do not delete the volumes between
the two runs. For routine smoke with immediate cleanup omit `--keep`,
`--receipt` and `--resume`. The command's checks are operational acceptance,
not a substitute for the existing gateway/isolation suites or a real browser
rendering check.
