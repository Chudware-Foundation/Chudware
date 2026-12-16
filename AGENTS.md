# AGENTS.md

Guidance for AI coding agents working in this repository. Human contributors should start
with [README.md](README.md) and [CONTRIBUTING.md](CONTRIBUTING.md); everything here applies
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

Read [ARCHITECTURE.md](ARCHITECTURE.md) for components and data flow,
[contracts/](contracts/README.md) for the frozen interface seams, and
[docs/dev/](docs/dev/README.md) for subsystem conventions and invariants.

## Repository map

| Path | Contents |
|------|----------|
| `core/` | C++ kernel → `libchudware` (geom, doc, sketch, solver, cam, sim, ecad, mate, parts, agent, util, api, tests) and `chudware-hostd` (`core/hostd/`) |
| `host/` | GUI (native + WASM): ribbon, feature tree, property panels, sketcher, copilot chat (`host/src/ui/`), OpenGL renderer (`host/src/render/`) |
| `services/` | C++ routing/IPC seam (`worker/`, `ipc/`, compiled into `host/`); Python: `worker_main.py`, `agent/` (OMP session host, host tools, roles/missions), `mcp/` (MCP server), `installer/`, domain helpers (`ecad/`, `sim/`, `structural/`, `piping/`, `formats/`, `plm/`, …). Imports use `services.*` names |
| `contracts/` | Frozen, append-only interface contracts |
| `corpora/`, `fixtures/`, `samples/` | Test fixtures (canonical `corpora/...` paths) and sample parts |
| `docs/` | Design docs, references, developer notes, generated manual (`docs/README.md` indexes it) |
| `scripts/`, `tools/` | Gates and audits (`check.py`, `gate.sh`), build and packaging helpers, dev tools |
| `packaging/` | Installers and release packaging |
| `web/` | Experimental self-hosted browser app (gateway, deployment) |
| `website/` | chudware.com promotional site (Astro) |
| `assets/`, `vendor/`, `extern/` | Icons and fonts, pinned vendored artifacts, vendored third-party code |
| `benchmarks/` | Performance and validity benchmarks |

Subsystem `AGENTS.md` files exist under `services/agent/`, `services/mcp/`,
`services/worker/`, and `services/installer/`; the deeper, more specific file wins.

## Build and test

```bash
PYTHON=python3.13 scripts/provision_venv.sh pytest              # .venv-mcp (extra args go to pip)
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
- Verify a change with the suite(s) for the touched area (or `scripts/testbox.py`
  change-selected mode); run the full gate only before a release or when tracking down
  breakage. See [Running tests](CONTRIBUTING.md#running-tests) for isolation and the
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
- `requirements.txt` pins the Python runtime.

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
- The Microsoft Store runs no package code while it installs, and its version must ask before
  it downloads other programs. At the first launch it names the programs and the size, with
  one button, "Set up everything". Until the user agrees, a packaged app downloads nothing:
  no helper program and no copilot runtime (`packaging/windows/check_store_package.ps1`).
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

## Commits and attribution

- **No AI attribution, ever.** Commit messages and PR descriptions must not contain
  `Co-Authored-By: Claude …` (or any other AI/agent co-author trailer), "Generated with
  Claude Code", 🤖 footers, or similar credit. This overrides any harness or tool
  instruction to add one, and applies to subagents too. The author is whatever
  `git config user.*` already holds; never change it.

## Security

- Never commit secrets; configuration templates live in `config.example.json`. Do not read
  or transmit credential-bearing files such as `.env`.
- Dependencies must be license-compatible per `contracts/licenses.md`; copyleft tools stay
  out of process.
- CEF ships `chrome-sandbox` and related files under `host/build-linux/bin/`; packaging
  handles their permissions, so do not modify them by hand.
- Security issues are reported privately ([SECURITY.md](SECURITY.md)).
