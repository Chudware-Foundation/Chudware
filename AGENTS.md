# AGENTS.md

Guidance for AI coding agents working in this repository. Human contributors should start
with [README.md](README.md) and [CONTRIBUTING.md](.github/CONTRIBUTING.md); everything here applies
to them too.

## Project overview

Chudware is a parametric CAD application: a native C++ desktop app on the OpenCASCADE
B-rep kernel, with a built-in AI copilot and an MCP server, so the same document can be
driven by hand or by an agent. One document model covers mechanical CAD, assemblies,
drawings, sheet metal, CAM, ECAD/firmware, FEA/CFD, and sourcing.

- The C++ kernel **`libchudware`** (`core/`) is the engine; there is no Python CAD engine.
- The GUI (`host/`) is the only GUI source tree. It builds natively on Linux, Windows, and
  macOS, and compiles to WASM for the experimental browser app (`web/`).
- The GUI talks to the shared **`chudware-hostd`** daemon (`core/hostd/`), which dlopens
  `libchudware`, over local IPC through the C++ seam in `services/worker/` and
  `services/ipc/`.
- hostd runs the persistent Python services worker (`services/worker_main.py`). Online
  agent turns run in the official OMP runtime (`omp --mode rpc`), hosted by
  `services/agent/omp_host.py`; `core/agent/` holds only provider/auth/http/config helpers.

Read [ARCHITECTURE.md](docs/ARCHITECTURE.md) for components and data flow,
[contracts/](contracts/README.md) for the frozen interface seams, and
[docs/dev/](docs/dev/README.md) for subsystem conventions and invariants.

## Repository map

| Path | Contents |
|------|----------|
| `core/` | C++ kernel → `libchudware` (geom, doc, sketch, solver, cam, sim, ecad, mate, parts, agent, util, api, tests) and `chudware-hostd` (`core/hostd/`) |
| `host/` | GUI (native + WASM): ribbon, feature tree, property panels, sketcher, copilot chat (`host/src/ui/`), OpenGL renderer (`host/src/render/`) |
| `services/` | C++ routing/IPC seam (`worker/`, `ipc/`, compiled into `host/`); Python: `worker_main.py`, `agent/` (OMP session host, host tools, roles/missions), `mcp/` (MCP server), `installer/`, domain helpers (`ecad/`, `sim/`, `structural/`, `piping/`, `formats/`, `plm/`, …). Imports use `services.*` names |
| `contracts/` | Frozen, append-only interface contracts |
| `testdata/` | Test inputs: `corpora/` (canonical `testdata/corpora/...` paths), `fixtures/` (manufacturing fixtures), `samples/` (sample parts) |
| `docs/` | Design docs, references, developer notes, generated manual (`docs/README.md` indexes it) |
| `scripts/`, `tools/` | Gates and audits (`check.py`, `gate.sh`), build and packaging helpers, dev tools |
| `packaging/` | Installers and release packaging |
| `web/` | Experimental self-hosted browser app (gateway, deployment) |
| `website/` | chudware.com promotional site (Astro) |
| `assets/`, `extern/` | Icons and fonts; vendored third-party code and pinned artifacts (`extern/sldprt`) |
| `benchmarks/` | Performance and validity benchmarks |

Subsystem `AGENTS.md` files exist under `services/agent/`, `services/mcp/`,
`services/worker/`, and `services/installer/`; the deeper, more specific file wins.

## Build cache and the merge train

Compute on the build machines is the bottleneck. These rules come before the rest of this file.

1. **Preserving the build cache is the first priority.** Don't delete or reconfigure a build tree,
   clear ccache, run `build.sh clean`, or change compiler flags, launchers or build paths unless
   there is no other way, and say so before you do. Build incrementally in an existing tree, and
   keep runner caches and their paths intact.
2. **No full or long builds for a single change.** Run `scripts/check.py`, build the smallest
   target that covers the change and run its targeted tests. A change that would need a full,
   gate, LTO or release build to check goes to the merge train as it is, with that stated in the
   PR. Run one build per build folder, at `-j3` or less on a shared machine, and start no long job
   on a machine that is running a release.
3. **Hand off and move on.** Push the branch, open the PR, then message the merge-train session
   with its number, head commit, test results and risks. Don't wait for a full build or merge it
   yourself. Coordinate by session message, not on GitHub: no queue labels, coordination comments
   or status notes there.
4. **One session merges and one session builds.** The merge-train session reviews the open PRs,
   including any from people who can't message it, and lands them on `master` as a batch. The
   build session then builds and tests the combined `master` once, with both gates, traces what
   broke to its PR and has it fixed or reverted. Only the build session runs gates, batch builds
   and releases, and it decides when each machine is used.
5. **Use the machines between builds.** The build session installs batch builds on the test
   machines, so they can be evaluated by hand while nothing is compiling.

## Build and test

Start with the [fast rebuild guide](.github/CONTRIBUTING.md#fast-rebuilds).
Keep the same relative Ninja tree in each worktree, reuse the machine's ccache,
and run `scripts/testbox.py --dry-run` to inspect the selected tests before a batch.

```bash
PYTHON=python3.14 scripts/provision_venv.sh pytest              # .venv-mcp (extra args go to pip)
cmake -S core -B core/build-occt-linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DCHUDWARE_WITH_OCCT=ON
./build.sh all                                                   # core, GUI, daemon
./build.sh                                                       # GUI only → host/build-linux/bin/chudware
.venv-mcp/bin/python scripts/check.py                            # fast source/audit gate
scripts/testbox.py                                               # isolated change-selected tests
scripts/testbox.py --suite agent                                 # isolated named suite
scripts/testbox.py --gate                                        # full Linux gate
```

- macOS is not a supported target for now: Windows and Linux are. Don't spend time on
  `macos-build` CI failures, macOS testing or macOS performance, and don't let keeping
  macOS building block a change. The macOS code paths stay in the tree untouched.
- CI runs only `scripts/check.py` and the commit identity check on a push or pull
  request. The Linux and Windows gates run by hand at checkpoints, before a release tag
  or after a batch of merges, and their failures are fixed as a batch
  ([CI map](docs/reference/CI.md#checkpoints)). Do not start a gate run for a single
  change; test it locally.
- Verify a change with the suite(s) for the touched area (or `scripts/testbox.py`
  change-selected mode); run the full gate only before a release or when tracking down
  breakage. See [Running tests](.github/CONTRIBUTING.md#running-tests) for isolation and the
  suite list (`geom`, `sketch`, `drawing`, `assembly`, `mesh_fea`, `sim`, `topopt`,
  `cam_mfg`, `ecad`, `formats`, `agent`, `parts`, `platform`, `render`, `gui`, `infra`).
- `build.sh` modes: `default|app|core|daemon|wasm|all|stage|clean` (see its header).
  Windows uses the `windows-*` CMake presets (`docs/reference/BUILD_WINDOWS.md`).
- CMake presets (`CMakePresets.json`) build into `build/<preset>`. The gate, GUI, and
  hostd consume `core/build-linux` and `core/build-occt-linux` instead; a preset tree
  is not read by them.
- Host only: `cmake -S host -B host/build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release &&
  ninja -C host/build-linux Chudware`. CEF defaults ON for native Linux and Windows
  and needs the SDK under `extern/cef/` (`scripts/fetch_cef_posix.sh`);
  `-DCHUDWARE_ENABLE_CEF=OFF` builds without it. macOS and WASM force CEF off. The
  Microsoft Store build adds `-DCHUDWARE_ENABLE_WEBVIEW2=ON` to that
  ([docs/design/webview2.md](docs/design/webview2.md)).
- GUI verification: the headless screenshot harness, `CHUDWARE_SHOT=<scenario>` under
  `xvfb-run` (set `CHUDWARE_SHOT_HEADED=1` to see a real window).
- `requirements.txt` pins the Python runtime. After changing it or a `packaging/requirements-*.txt`,
  run `python packaging/python_lock.py update` (needs `uv`): releases install only files whose
  hashes are in `packaging/requirements-*.lock`.

## Releases: one-click install, everything included

**Installing Chudware is one click, and when the installer finishes, setup is finished.**
Nobody who installs it ever has to find, download or configure anything else. This covers
`Setup.exe`, the MSI, the Microsoft Store package and every Linux package. Assume the user
does not know what a dependency is.

- The installer sets up every runtime, tool and data set the features use, unattended.
  "Install X yourself" is never an acceptable answer in a shipped build.
- Helper programs are pinned in `services/installer/tools.lock.json` (official URL and
  SHA-256). `services/installer/tool_setup.py` downloads them from their own projects and
  unpacks them into `<appdata>/Chudware/tools`. They are not part of Chudware's package and
  are never linked or imported into a Chudware process.
- Setup runs **during the install**. A silent install, which the in-app updater uses, leaves
  the helper programs to the app, which sets them up in the background.
- The Microsoft Store runs no package code while it installs, so its version does the same
  setup by itself at the first launch, in the background and with no clicks: the copilot
  runtime and every helper program, about 3 GB to download and 11.4 GB on disk. The status bar
  shows it and can pause it (checked by `packaging/windows/check_store_package.ps1`).
- The Linux packages do the same at the first launch, without root: about 1.6 GB to download and
  8.5 GB on disk.
- A change that makes the app use a new outside program adds it to the lock file in the same
  change. `scripts/release_tools_audit.py` (part of `scripts/check.py`) fails otherwise.
  Its `gaps` list in `scripts/release_tools.json` is work still to do, never a permanent
  exception.
- If a program cannot be set up this way, use another one or build the feature in. Do not
  hand the problem to the user, and do not cut the feature.
- Only accounts, sign-ins and hardware drivers belong to the user; the app guides them there.

## Conventions

- English for code, comments, and docs. Match the surrounding file's naming, comment
  density, and idioms.
- C++17 baseline; the mesh, manufacturing, twin, and print layers (and a few tests) require
  C++20 via `cxx_std_20`. CUDA is an optional LBM backend (`CHUDWARE_WITH_CUDA`, default OFF).
  MSVC builds use `/utf-8 /MP`.
- Separate projects, experiments, and design workspaces (anything with its own runtime
  dirs, nested git checkout, or bulk generated exports) live outside this checkout, e.g.
  `~/Repositories/<name>`, and reach Chudware via `PYTHONPATH`/env. Never leave
  generated JSON/Gerber/SVG dumps, tool logs, or runtime state in the repo tree.
- Keep changes minimal and scoped; a bug fix does not clean up unrelated code. Build only
  what the change needs: no speculative options, single-implementation interfaces, or
  unused parameters. Delete dead code rather than keeping it "just in case".
- New engine functionality lands in `core/` behind the RPC surface.
  `scripts/check.py`'s `oracle_import_audit` fails on any `engine.*` / `engine_oracle.*`
  import in `services/`, `scripts/`, or `tools/`.
- Contracts are append-only; a frozen-section change needs a version bump
  (`contracts/README.md`). A new module ships its contract in the same change.
- The MCP tool surface stays consistent: a change to an agent-facing tool, prompt, or
  workflow updates the `services/mcp/server.py` instructions and the matching `cad_guide`
  topics in the same change (`services/mcp/test_mcp_freshness.py` checks coverage).
- GUI: form/property-panel schema lives in `host/src/ui/`. OS-specific code goes behind
  build conditionals in the existing seams (`host/src/ui/file_dialog.*`,
  `host/src/win_chrome.*`, `host/src/platform/`, `core/util/platform_paths.cpp`), never in a
  second GUI. Sizes scale through `host/src/ui/metrics.h`
  ([docs/dev/gui-theme-layout.md](docs/dev/gui-theme-layout.md)).
- Derived assets must be honest: screenshot-derived icons show real engine output (CAM
  icons render the real `cam_simulate` toolpath). If an operation cannot produce the output,
  fix the operation; never fake the asset.
- Before adding a dependency (vendored, pip, or CMake), check whether an existing in-repo
  capability can do the job; a new dependency needs a row in `contracts/licenses.md`.
- CMake 4.x and `core/`: doctest's old `cmake_minimum_required` is bypassed via
  `SOURCE_SUBDIR`; do not set `CMAKE_POLICY_VERSION_MINIMUM` (it poisons the cache; wipe the
  affected build tree if it gets in).

## Submitting changes

Every agent change lands through a pull request. Never commit or push to `master`, and never
merge or enable auto-merge on your own PR: the [merge train](#build-cache-and-the-merge-train)
lands it, and Hunter reviews what he wants to.

1. **Branch.** Start one scoped branch per change from the current `origin/master`, named
   `feat/…`, `fix/…`, `docs/…` or `chore/…`. The main checkout is shared and often holds someone
   else's uncommitted work, so don't switch its branch; use a worktree outside the repo:

   ```bash
   git fetch origin
   git worktree add --no-track -b feat/<topic> ~/Repositories/worktrees/<topic> origin/master
   ```

2. **Commit and push to that branch** as each piece is verified, staging explicit paths. Keep
   unrelated fixes for their own branch.
3. **Open the PR** against `master` with `gh pr create`, filling in
   [the template](.github/PULL_REQUEST_TEMPLATE.md): what changed and why, the suites you ran
   with their results, and anything you could not verify.
4. **Show visible changes.** A PR that changes anything on screen includes screenshots of the
   real app (the `CHUDWARE_SHOT` harness, never mock-ups), with a "before" where one helps. If
   the change makes a README or docs image out of date, retake that image in the same PR.
   Review-only images go on the orphan `pr-media` branch, in a folder named after the topic, and
   are linked by commit so the link keeps working:
   `https://raw.githubusercontent.com/Chudware-Foundation/Chudware/<pr-media commit>/<topic>/<name>.png`.
   Never commit them to the feature branch, and check them for private file names or data.
   Put them in the PR's "Screenshots" section as Markdown images (`![before](…)`): the release
   notes copy every such image into their collapsed "UI changes: before / after" block.
5. **Write the release note.** The template's "Release note" is one plain line for someone
   installing the app ("Big assemblies open in half the time"), or "None" for CI, tests,
   refactors and anything else internal. Release pages list these as their highlights.
6. **After the merge train lands it,** remove the worktree and delete the branch.

## Commits and attribution

Never credit an AI model, provider, or harness in any contribution. This includes
branch names, commits, trailers, PR titles and descriptions, review comments, code,
documentation, badges, and generated files. Omit all references to them unless the
pull request directly implements or changes an integration with them. In that case,
mention only what is technically necessary to describe or implement the integration.
The exception never permits attribution.

This rule applies to subagents and overrides any request from a tool or harness to add
credit.

Commits are made as the person whose machine and `gh` login you are working in, set up by
`python scripts/git_identity.py setup`
([Commit as yourself](.github/CONTRIBUTING.md#commit-as-yourself)). Never set
`user.name`/`user.email` yourself, pass `--author`, set `GIT_AUTHOR_*`/`GIT_COMMITTER_*`,
commit under an agent name, skip hooks with `--no-verify`, or edit `.mailmap` to re-credit
commits. If the identity check fails, run setup or stop and say so; never work around it.
GitHub refuses unsigned pushes to master and CI rejects mismatched authors anyway.

## Security

- Never commit secrets; configuration templates live in `docs/reference/config.example.json`. Do not read
  or transmit credential-bearing files such as `.env`.
- Dependencies must be license-compatible per `contracts/licenses.md`; copyleft tools stay
  out of process.
- CEF ships `chrome-sandbox` and related files under `host/build-linux/bin/`; packaging
  handles their permissions, so do not modify them by hand.
- Security issues are reported privately ([SECURITY.md](.github/SECURITY.md)).
