# Contributing to Chudware

Thanks for your interest in improving Chudware. This guide covers how to propose changes,
the checks a change must pass, and the project's code and dependency rules. By
participating you agree to follow the [Code of Conduct](CODE_OF_CONDUCT.md).

## Issues

- Search existing issues before opening a new one.
- For bugs, include the version or commit, the platform, steps to reproduce, and what you
  expected versus what happened. A small `.step+` file or a screenshot helps.
- For feature requests, describe the workflow you are trying to accomplish.
- Report security vulnerabilities privately as described in [SECURITY.md](SECURITY.md),
  never in a public issue.

## Pull requests

Use a separate, scoped feature branch and pull request for each change. Name branches
for the work, for example `feat/supplier-quoting`. Split unrelated work into separate
branches and pull requests.

Never credit an AI model, provider, or harness in any contribution. This includes
branch names, commits, trailers, PR titles and descriptions, review comments, code,
documentation, badges, and generated files. Omit all references to them unless the
pull request directly implements or changes an integration with them. In that case,
mention only what is technically necessary to describe or implement the integration.
The exception never permits attribution.

1. Fork the repository if needed and create your feature branch from the default branch.
2. Keep each pull request focused on one change. Large or cross-cutting changes (a new
   module, a contract change, a new dependency) are easier to land after a short design
   discussion in an issue.
3. Add or update tests for the behavior you change, and update the docs that describe it.
4. Run the checks below and make sure they pass.
5. Open the pull request with a description of what changed and why, and link the issue it
   addresses. Include screenshots of the running app for anything that changes on screen,
   and fill in the template's one-line "Release note" (or "None"): release pages list these
   as their highlights.

All changes, including those written by AI agents, go through a reviewed pull request rather than
a direct push to `master`. Agents also follow
[Submitting changes](../AGENTS.md#submitting-changes), which covers branches, worktrees and where
screenshots go.

## Development setup

Follow [Building from source](../README.md#building-from-source) to create the Python service
environment (`.venv-mcp`) and build the native targets. Requirements in short: CMake 3.24+,
Ninja, a C++20 toolchain (GCC/Clang on Linux, AppleClang on macOS, Visual Studio 2022 on
Windows), OCCT 7.9, and Python 3.14 (3.12 and 3.13 also work). C++17 is the baseline; the mesh,
manufacturing, twin, and print layers require C++20. CUDA is an optional LBM backend
(`CHUDWARE_WITH_CUDA`, default OFF). Windows specifics are in
[docs/reference/BUILD_WINDOWS.md](../docs/reference/BUILD_WINDOWS.md).

### Fast rebuilds

For faster native rebuilds, install ccache once and keep the same build directory name
in each worktree. For example, use `core/build-occt-linux` in both Linux checkouts.
CMake detects ccache on the compiler path or as a separate launcher. The cache is local
to the machine. An existing `CCACHE_BASEDIR` or explicit CMake compiler launcher takes
precedence. Use `ccache -s` to inspect reuse. With ccache enabled, openNURBS trades a
slower first compile for reuse across worktrees, particularly on Windows.

With Ninja and CMake 4.2 or later, the largest native sources share a job pool sized from
available memory at configure time. Other sources can use the remaining build slots.
Set `CMAKE_BUILD_PARALLEL_LEVEL` to bound the overall concurrency of `cmake --build`
on a busy machine.

From the root of a fresh Linux worktree with the prerequisites above, configure
the OCCT tree once. This keeps Release optimization (`-O3` with GCC). Use a lower
job count if another build is active or available RAM is tight.

```bash
export CMAKE_BUILD_PARALLEL_LEVEL=6
cmake -S core -B core/build-occt-linux -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHUDWARE_WITH_OCCT=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
./build.sh daemon
ccache -s
```

Reuse that tree for subsequent edits. Pick the smallest command for the change.

| Change | Command |
|---|---|
| Engine or hostd, including staging the library for the GUI | `./build.sh daemon` |
| GUI only, with the CEF SDK provisioned | `./build.sh app` |
| Engine and GUI | `./build.sh all` |
| Document tests | `cmake --build core/build-occt-linux --target test_document` then `ctest --test-dir core/build-occt-linux -R '^document$' --no-tests=error --output-on-failure` |
| Uncommitted changes, including Python | `scripts/testbox.py --jobs 4` |
| A merged batch | `scripts/testbox.py --jobs 4 --since <last-tested-commit>` |

For a single session implementation change, edit the relevant `core/doc/session_*.cpp`
file. Keep implementation details out of public headers. Consumers that only
need `OpError` can include `doc/op_error.h` directly. Avoid deleting the build
tree or clearing the cache between edits. Compare `ccache -s` before and after a
build. If reuse is poor, check the compiler, build flags, relative build paths
and any inherited `CCACHE_BASEDIR` pointing at another checkout. Each machine
has its own cache. See [Windows builds](../docs/reference/BUILD_WINDOWS.md)
for the Windows presets.

For browser work, start with [web/README.md](../web/README.md). The Compose path builds
the browser bundle, native engine and non-AI Python workers without the optional
online-agent SDK/runtime. Native provisioning uses the SHA-256-pinned SDK source
archive in `requirements.txt`. The [Oh My Pi](https://github.com/can1357/oh-my-pi) runtime
itself is not vendored: Chudware uses the user's official `omp` install, installs it from
omp's build service when missing (`python -m services.agent.omp_runtime install`) and keeps
it current with `omp update`; `CHUDWARE_OMP_BIN` pins an exact binary. See
[runtime setup](../README.md#optional-online-agent-setup) and the
[integration boundary](../docs/dev/omp-integration.md).

### Commit as yourself

Every commit is authored, committed and signed by the person who made it, under the
GitHub account they are signed into with the GitHub CLI on that machine. Once per clone
(and again after `gh auth switch`), with `gh auth login` done:

```bash
python scripts/git_identity.py setup
```

It sets this clone's `user.name`/`user.email` to your GitHub login and noreply address,
creates an SSH signing key and registers it on your account (gh asks once for the
`admin:ssh_signing_key` scope), turns on signing, and enables the hooks in
`scripts/hooks` (identity, commit message and standards checks). Never set
`user.name`/`user.email` by hand, pass `--author`, export `GIT_AUTHOR_*` or
`GIT_COMMITTER_*`, borrow someone else's machine or account, credit an AI tool, or fix
authorship afterwards with `.mailmap`. The hooks refuse these locally; GitHub refuses
unsigned pushes to master, and the `commit-identity` workflow fails any commit whose
author is not the account that signed it.

## Running tests

Tests may run directly on a developer host, including native Windows
(`scripts/test_lite.py --suite <name>`), or isolated in a container through
`scripts/testbox.py`. The root `conftest.py` points data roots at temp directories either
way, but a host run still shares the build trees, loopback ports and CPU with a live app:
use `CHUDWARE_ENGINE_DAEMON=0` (or a private daemon) for engine tests, and prefer testbox
for long or parallel runs.

On a standalone run, `test_lite.py` gives CTest one process per four available CPUs
(at least one). Set `CTEST_PARALLEL_LEVEL` to override it. Testbox uses its own job
budget. Tests marked `RUN_SERIAL` still run alone.

Verify a change with the suite(s) for the area you touched (`--suite <name>[,<name>]`),
or let `scripts/testbox.py` select tests from your changes. Each suite stays under five
minutes warm; a suite run over that prints a warning, and a suite that keeps tripping it
warm gets split. Run the full gate (`scripts/testbox.py --gate`) only before a release or
when tracking down breakage across areas.

On a POSIX developer host, use `scripts/testbox.py` from the repository root. It
builds a Fedora 44 Podman image and runs against a private working-tree snapshot,
with separate cached build trees per slot:

```bash
scripts/testbox.py --list-suites
scripts/testbox.py --suite agent
scripts/testbox.py --suite geom,sketch --suite drawing
scripts/testbox.py --dry-run
scripts/testbox.py
scripts/testbox.py --gate
```

Add `--dry-run` to inspect the plan. For a committed change, use `--since HEAD^`
or the last tested commit so the selector can compare actual source revisions.
Changed tests and direct dependencies stay selected. For edits confined to
document recovery text or specific rendering helpers, the selector checks
affected suites and references. A missing baseline or broader edit keeps all
matched importers. Parallel runs group Python files using the same boundaries
as the gate. Use `--jobs 1` for per-file isolation and timing.

Review the unmatched paths in the plan and add the relevant `--suite` run
when needed. A timeout leaves the run incomplete. For large batches, use
`--budget 1500` (seconds). Before tagging, verify the same commit with the
[release checks](../docs/reference/RELEASING.md).

The default run selects tests from changes and has a 300-second budget; `--files`,
`--since` and `--budget` refine it. Named suites cover core and host CTest tests
and Python tests; selecting Python tests also builds the required app, hostd and
shape worker runtimes. The suites are `geom`, `sketch`, `drawing`, `assembly`,
`mesh_fea`, `sim`, `topopt`, `cam_mfg`, `ecad`, `formats`, `agent`, `parts`,
`platform`, `render` (renderer, viewport, camera, tessellation, screenshots), `gui`
(generic GUI shell, widgets, theme, icons) and `infra`. GUI tests live in the suite of
their product area. For every new test, assign its CTest name or pytest path
in `scripts/test_suites.json`: CMake rejects unassigned CTest tests and
`scripts/check.py` rejects unowned pytest files.

For a focused check between suite runs, filter the document tests by source file.
This example runs the history cases in a configured Linux OCCT tree.

```bash
cmake --build core/build-occt-linux --target test_document
core/build-occt-linux/bin/test_document --source-file='*test_document_history.cpp'
```

Check the case count in the output. A mistyped filter can match zero cases.
The `document` CTest and the `geom` suite still run all the document test files.

By default testbox chooses the first reachable SSH host with Podman and rsync from
the space-separated `CHUDWARE_TESTBOX_HOSTS` environment variable, or, when unset,
from `~/.config/chudware/testbox.json`:

```json
{"hosts": ["ssh-alias"]}
```

If none is available it uses local Podman. Everything testbox stores (slots, their
build trees, a private Podman image store and a ccache shared by all slots, so a fresh
slot reuses compiled objects) lives under `~/.cache/chudware-testbox`
on the execution host; symlink that directory onto a larger disk if needed. Hosts with
less than 30 GiB free there are skipped, and an explicit `--host` fails fast. Use
`--host local` to force local execution or `--host <ssh-alias>` to select a remote
host. Containers are capped at `nproc - 2` CPUs and run niced so the live app stays
responsive; `--jobs N` lowers parallelism further. Run logs are copied to
`.cache/testbox/<host>-<timestamp>/`. The runner
requires POSIX facilities and does not run directly under native Windows Python.
Windows has its own release row: the `windows-gate` workflow builds the
`windows-occt` engine and the host GUI, runs `scripts/test_lite.py --suite` natively
against that engine and runs both CTest trees (see the
[Windows guide](../docs/reference/BUILD_WINDOWS.md)).

`scripts/testbox.py --gate` runs the authoritative full Linux gate, including source
audits, core tests by suite, GUI and runtime builds, Python suites and screenshot
smokes. Missing toolchains cause SKIPs; CI enables strict mode to make them fatal.
See the [CI workflow map](../docs/reference/CI.md) for CI-specific coverage.

For source-only audits without a native build, run `.venv-mcp/bin/python
scripts/check.py` using the provisioned service environment; `CHECK_PYTHON` selects
another interpreter. Real systemd quota/isolation tests need deliberately provisioned
disposable quota roots and may skip without them; ordinary unit tests do not prove
kernel sandbox coverage.

Other checks:
  - Browser client: `./build.sh wasm` builds and stages the bundle and runs the asset
    parity check. It needs emsdk; the container build supplies its pinned toolchain.
  - Container or gateway behavior: use a disposable Compose project/volumes, never a
    running user's workspace. Exercise a real model operation and Python-backed
    operation, save/reopen across restart, and workspace upload/download. `/healthz`
    alone checks gateway liveness, not usable geometry.
    The executable local deployment probe is:

    ```bash
    .venv-mcp/bin/python web/deploy/smoke.py http://127.0.0.1:8300
    ```

    It checks real browser assets/security, native geometry/save/reopen/mesh and a
    general Python worker, creating/removing only its UUID-named smoke file. It does
    not start a deployment. For persistence, run once with
    `--keep --receipt /tmp/chudware-smoke.json` (choose a new receipt path), recreate
    the scratch deployment without deleting volumes, then run with
    `--resume /tmp/chudware-smoke.json` to reopen, verify and clean up. Do not point
    this local unauthenticated probe at an authenticated public proxy.

    For proxy changes, check
    unauthenticated HTTP and WebSocket denial, authenticated access to every route,
    same-origin enforcement, allowed hosts, and COOP/COEP headers. See the web guide's
    [health and troubleshooting](../web/README.md#health-logs-and-troubleshooting).

Continuous integration runs the same checks on every pull request; see
[docs/reference/CI.md](../docs/reference/CI.md).

## Code guidelines

- **New engine functionality lands in `core/` (C++)** behind the RPC surface. There is no
  Python CAD engine; `scripts/check.py`'s `oracle_import_audit` fails on any `engine.*` /
  `engine_oracle.*` import under `services/`, `scripts/`, or `tools/`. Python under
  `services/` is for the MCP server, the agent host and policy, and helpers with no C++
  counterpart.
- **Contracts first.** Interfaces between components are frozen in
  [contracts/](../contracts/README.md). A new module ships its contract in the same change; a
  change to a frozen section bumps its version as described in `contracts/README.md`.
- **Keep the MCP surface consistent.** A change to an agent-facing tool, prompt, or
  workflow updates the server instructions in `services/mcp/server.py` and the matching
  `cad_guide` topics in the same change.
- **Match the surrounding code.** Follow the existing naming, comment density, and idioms
  of the file you are editing. Code, comments, and docs are in English.
- **Keep changes minimal.** A bug fix does not reformat or refactor unrelated code. Build
  what the change needs: no speculative options, extension points, or single-use
  abstractions. Delete dead code instead of commenting it out.
- **GUI code** lives in `host/`, the single GUI source tree for the native and WASM builds.
  Platform-specific behavior belongs behind build conditionals in the existing seams, not
  in a second GUI. Sizing and theming go through the shared metrics and theme tokens.
- Subsystem conventions and invariants are collected in [docs/dev/](../docs/dev/README.md);
  some directories also carry a local `AGENTS.md` with notes for that subsystem.

## Dependencies and licensing

The authoritative dependency ledger is [contracts/licenses.md](../contracts/licenses.md); open
compliance items are tracked in [contracts/license_debt.md](../contracts/license_debt.md), and
the notices that ship with the app are in [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).

- **Ledger row before use.** Every new dependency (vendored code, Python package, CMake
  fetch, external binary, or model weights) gets a ledger row with its SPDX license, role,
  and posture in the same pull request. Prefer an existing in-repo capability over a new
  dependency.
- **In-process only when license-compatible.** Linked or imported dependencies must be
  permissively licensed, or LGPL linked dynamically (as for OCCT).
- **Copyleft tools stay out of process.** GPL and AGPL tools run as separate programs and
  are never linked, imported in-process, or copied into the source tree. Setup downloads
  them, unmodified, from their own projects.
- **Releases are one-click and complete.** Setup finishes during the install, and users never
  have to find a dependency. A new outside program goes into
  `services/installer/tools.lock.json` in the same change; CI checks it. See
  [Releases](../AGENTS.md#releases-one-click-install-everything-included).
- **Excluded stays excluded.** A dependency the ledger marks excluded is not used.

If a dependency's license is unclear, raise it in the pull request before relying on it.

**Format reverse engineering must be clean-room.** Interoperability reverse engineering is
protected (for example under DMCA §1201(f) and Article 6 of the EU Software Directive) only
when no competitor source code, SDK, or EULA-restricted tooling is used. Do not contribute
code derived from such material.

## License of contributions

Chudware is licensed under the [MIT License](../LICENSE). By submitting a contribution, you
agree that it is licensed under the same terms and that you have the right to submit it.
