# Contributing to Chudware

## Rules for every commit

These are not negotiable. A pull request that breaks one is not merged.

1. **No AI attribution.** Never credit an AI model, provider, agent or harness anywhere:
   branch names, commit messages, trailers (`Co-Authored-By` and the like), PR titles and
   descriptions, review comments, code, docs, badges or generated files. You may name one
   only where a pull request implements an integration with it, and only as far as the code
   needs. That exception never covers credit.
2. **No false git attribution.** Commits are authored and committed by the person who made
   them. Never set `user.name`/`user.email` by hand, pass `--author`, export `GIT_AUTHOR_*`
   or `GIT_COMMITTER_*`, commit under an agent or bot name, use someone else's machine or
   account, or rewrite authorship afterwards (including through `.mailmap`).
3. **Signed commits from your own account.** Every commit is signed with a key registered to
   the GitHub account that opens the pull request. Unsigned commits and commits whose author
   is not the signing account are rejected.

### Commit as yourself

With `gh auth login` done, run this once per clone, and again after `gh auth switch`:

```bash
python scripts/git_identity.py setup
```

It sets the clone's `user.name`/`user.email` to your GitHub login and noreply address,
creates an SSH signing key and registers it on your account (gh asks once for the
`admin:ssh_signing_key` scope), turns on signing, and enables the hooks in `scripts/hooks`.
The hooks refuse the cases above locally. GitHub refuses unsigned pushes to `master`, and
the `commit-identity` workflow fails any commit whose author is not the account that signed
it. Do not skip the hooks with `--no-verify`.

## Issues

- Search existing issues first.
- For a bug, give the version or commit, the platform, the steps to reproduce, and what you
  expected against what happened. A small `.step+` file or a screenshot helps.
- For a feature, describe the workflow you are trying to accomplish.
- Report vulnerabilities privately, as [SECURITY.md](SECURITY.md) describes, never in a
  public issue.

## Pull requests

1. Branch from `master`, one scoped branch per change, named for the work
   (`feat/supplier-quoting`, `fix/...`, `docs/...`, `chore/...`). Fork first if you
   don't have write access.
2. Keep each pull request to one change. Open an issue before starting a new module, a
   contract change or a new dependency.
3. Add or update tests for the behavior you change, and update the docs that describe it.
4. Test locally: the suites for the area you touched and `scripts/check.py` (see
   [Testing and release batches](#testing-and-release-batches)).
5. Fill in [the template](PULL_REQUEST_TEMPLATE.md): what changed and why, the suites you
   ran and their results, and anything you could not verify. Anything that changes on screen
   needs screenshots of the real app. The "Release note" line is one plain sentence for
   users, or "None"; release pages list these as highlights.

Every change, from people or agents, goes through a reviewed pull request; nobody pushes to
`master` directly. Agents also follow [Submitting changes](../AGENTS.md#submitting-changes).

## Development setup

Follow [Get it](../README.md#get-it) to provision the Python service environment
(`.venv-mcp`) and build the native targets. You need CMake 3.24+, Ninja, a C++20 toolchain
(GCC or Clang on Linux, Visual Studio 2022 on Windows), OCCT 7.9 and Python 3.14 (3.12 and
3.13 also work). C++17 is the baseline; the mesh, manufacturing, twin and print layers need
C++20. CUDA is an optional LBM backend (`CHUDWARE_WITH_CUDA`, default OFF). Windows
specifics are in [BUILD_WINDOWS.md](../docs/reference/BUILD_WINDOWS.md). macOS is not a
supported target.

The copilot runs on the user's official [Oh My Pi](https://github.com/can1357/oh-my-pi)
install, which is not vendored. Chudware installs it when it is missing
(`python -m services.agent.omp_runtime install`) and keeps it current with `omp update`;
`CHUDWARE_OMP_BIN` pins an exact binary. See the
[integration notes](../docs/dev/omp-integration.md). For browser work, start with
[web/README.md](../web/README.md).

### Fast rebuilds

Install ccache and use the same build directory name in every worktree (for example
`core/build-occt-linux`), so worktrees share the machine's cache. Configure once per
worktree; use a lower job count if another build is running or memory is tight:

```bash
export CMAKE_BUILD_PARALLEL_LEVEL=6
cmake -S core -B core/build-occt-linux -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHUDWARE_WITH_OCCT=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
./build.sh daemon
```

Then use the smallest command that covers the change:

| Change | Command |
|---|---|
| Engine or hostd, including staging the library for the GUI | `./build.sh daemon` |
| GUI only, with the CEF SDK provisioned | `./build.sh app` |
| Engine and GUI | `./build.sh all` |
| Document tests | `cmake --build core/build-occt-linux --target test_document` then `ctest --test-dir core/build-occt-linux -R '^document$' --no-tests=error --output-on-failure` |
| On Windows: engine and hostd, or the GUI | `build.bat core`, or `build.bat host` |
| On Windows: tests for changed files | `.venv-mcp\Scripts\python scripts\test_lite.py --files <changed files>` |
| Uncommitted changes, including Python | `scripts/testbox.py --jobs 4` |
| A merged batch | `scripts/testbox.py --jobs 4 --since <last-tested-commit>` |

Don't delete the build tree or clear the cache between edits. If `ccache -s` shows poor
reuse, check the compiler, build flags, relative build paths and any inherited
`CCACHE_BASEDIR`. With Ninja and CMake 4.2+, the largest sources share a memory-sized job
pool. Session implementation changes go in the matching `core/doc/session_*.cpp`; keep
implementation details out of public headers (code that only needs `OpError` includes
`doc/op_error.h`).

## Testing and release batches

The full native build and test gates run on a small number of self-hosted machines, and a
single gate run takes about an hour. To keep that capacity for releases, changes are tested
locally and gated in batches, not one pull request at a time.

- **You test your change locally, before opening the pull request.** Run the suites for the
  area you touched and `scripts/check.py` (see [Running tests](#running-tests)), and list
  the commands and results in the pull request. A pull request with no local test results
  is not reviewed.
- **CI on a pull request is deliberately light.** Only `fast-gate` (`scripts/check.py` on
  Linux and Windows) and `commit-identity` run, plus `packaging-check` when packaging or
  installer files change. CI does not compile or test your branch.
- **Don't start the full gates for a pull request.** `linux-gate`, `windows-gate` and
  `self-host` are started by maintainers, never for a single change.
- **Merged work ships in batches.** Merges accumulate on `master`. At a checkpoint (before a
  release tag, or after a batch of merges) a maintainer runs the full gates once on that
  commit. Failures are fixed together in follow-up pull requests, the gates run again, and
  the batch is tagged as a release. If your change breaks a checkpoint, expect to be asked
  to fix it.
- **Keep pull requests small and focused**, so a checkpoint failure points to one change.

See the [CI map](../docs/reference/CI.md#checkpoints) for the workflows and
[RELEASING.md](../docs/reference/RELEASING.md) for the release steps.

## Running tests

Test the area you touched. Run the full gate only before a release or when tracking down
breakage across areas.

```bash
scripts/testbox.py --dry-run                            # show what would run
scripts/testbox.py                                      # tests selected from your changes
scripts/testbox.py --suite geom,sketch --suite drawing  # named suites
scripts/testbox.py --list-suites
scripts/testbox.py --gate                               # full Linux gate
.venv-mcp/bin/python scripts/check.py                   # source audits, no native build
```

The suites are `geom`, `sketch`, `drawing`, `assembly`, `mesh_fea`, `sim`, `topopt`,
`cam_mfg`, `ecad`, `formats`, `agent`, `parts`, `platform`, `render` (renderer, viewport,
camera, tessellation, screenshots), `gui` (shell, widgets, theme, icons) and `infra`. GUI
tests belong to the suite of their product area. Each suite stays under five minutes warm.
Every new test needs an owner in `scripts/test_suites.json`: CMake rejects unassigned
CTest tests and `scripts/check.py` rejects unowned pytest files.

**testbox** builds a Fedora 44 Podman image and runs against a private snapshot of your
working tree, with cached build trees per slot. It uses the first reachable SSH host with
Podman and rsync from `CHUDWARE_TESTBOX_HOSTS` (space-separated) or
`~/.config/chudware/testbox.json` (`{"hosts": ["ssh-alias"]}`), and otherwise local
Podman; `--host local` or `--host <alias>` forces the choice. Its state lives in
`~/.cache/chudware-testbox` on the execution host, which needs 30 GiB free. Containers
are capped at `nproc - 2` CPUs and niced. `--jobs N` lowers parallelism, and `--jobs 1`
isolates and times each file. `--since <commit>` selects against a committed baseline,
`--files` names files, and `--budget <seconds>` (default 300; use 1500 for large batches)
bounds the run. A timeout leaves the run incomplete. Review the plan's unmatched paths and
add a `--suite` where needed. Logs land in `.cache/testbox/<host>-<timestamp>/`. testbox
needs POSIX and does not run under native Windows Python.

**On the host**, including native Windows, use `scripts/test_lite.py --suite <name>`. The
root `conftest.py` points data roots at temp directories, but a host run still shares
build trees, ports and CPU with a running app: set `CHUDWARE_ENGINE_DAEMON=0` (or use a
private daemon) for engine tests. CTest parallelism defaults to one process per four CPUs;
`CTEST_PARALLEL_LEVEL` overrides it.

For a focused check between suite runs, filter the document tests by source file and check
the case count, because a mistyped filter matches nothing:

```bash
cmake --build core/build-occt-linux --target test_document
core/build-occt-linux/bin/test_document --source-file='*test_document_history.cpp'
```

Other checks:

- **Browser client:** `./build.sh wasm` builds and stages the bundle and runs the asset
  parity check (needs emsdk; the container build pins it).
- **Container or gateway:** use a disposable Compose project and volumes, never a live
  workspace. `.venv-mcp/bin/python web/deploy/smoke.py http://127.0.0.1:8300` checks
  browser assets and security, native geometry with save, reopen, mesh and STEP/IGES/BREP import, and a Python
  worker. For persistence, run it with `--keep --receipt <new path>`, recreate the
  deployment while keeping the volumes, then run it with `--resume <path>`. Never point it
  at an authenticated public proxy. For proxy changes, also check HTTP and WebSocket
  denial without authentication, authenticated access to every route, same-origin
  enforcement, allowed hosts and COOP/COEP headers
  ([troubleshooting](../web/README.md#health-logs-and-troubleshooting)).
- **Windows:** the `windows-gate` workflow builds the `windows-occt` engine and the GUI
  and runs the suites natively ([BUILD_WINDOWS.md](../docs/reference/BUILD_WINDOWS.md)).

## Code guidelines

- **Engine work goes in `core/` (C++)**, behind the RPC surface. There is no Python CAD
  engine: `scripts/check.py` fails on any `engine.*` or `engine_oracle.*` import under
  `services/`, `scripts/` or `tools/`. Python in `services/` is for the MCP server, the
  agent host and helpers with no C++ counterpart.
- **Contracts first.** Interfaces between components are frozen in
  [contracts/](../contracts/README.md). A new module ships its contract in the same change,
  and a change to a frozen section bumps its version.
- **Keep the MCP surface consistent.** A change to an agent-facing tool, prompt or workflow
  updates `services/mcp/server.py` and the matching `cad_guide` topics in the same change.
- **Match the file you're in:** its naming, comment density and idioms. Everything is in
  English.
- **Keep changes minimal.** No unrelated refactors, speculative options or single-use
  abstractions. Delete dead code; don't comment it out.
- **One GUI.** `host/` is the only GUI source tree, for native and WASM. Platform code goes
  behind build conditionals in the existing seams. Sizes and colours go through the shared
  metrics and theme tokens.
- Subsystem conventions live in [docs/dev/](../docs/dev/README.md) and in the local
  `AGENTS.md` files.

## Dependencies and licensing

The dependency ledger is [contracts/licenses.md](../contracts/licenses.md). Open compliance
items are in [contracts/license_debt.md](../contracts/license_debt.md), and the notices
that ship with the app are in [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).

- Prefer what the repo already has. A new dependency (vendored code, Python package, CMake
  fetch, external binary or model weights) gets a ledger row with its SPDX license, role and
  posture in the same pull request.
- Anything linked or imported must be permissively licensed, or LGPL linked dynamically
  (as OCCT is).
- GPL and AGPL tools run as separate programs. They are never linked, imported or copied
  into the tree; setup downloads them unmodified from their own projects.
- Installs are one click and complete. A new outside program goes into
  `services/installer/tools.lock.json` in the same change, and CI checks it
  ([Releases](../AGENTS.md#releases-one-click-install-everything-included)).
- A dependency the ledger marks excluded stays excluded. If a license is unclear, raise it
  in the pull request before relying on it.

**Format reverse engineering is clean-room only.** Interoperability work is protected (for
example under DMCA §1201(f) and Article 6 of the EU Software Directive) only when no
competitor source code, SDK or EULA-restricted tooling is involved. Don't contribute code
derived from such material.

## License

Chudware is [MIT](../LICENSE) licensed. By submitting a contribution you agree it is
licensed under the same terms and that you have the right to submit it.
