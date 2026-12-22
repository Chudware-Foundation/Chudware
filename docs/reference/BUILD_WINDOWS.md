# Building Chudware on Windows

The `windows-core` (OCCT off) and `windows-occt` (OCCT + Polyhedral-FEA) presets configure
MSVC + Ninja builds in `CMakePresets.json`. The Windows CI row
(`.github/workflows/windows-gate.yml`, GitHub-hosted) builds `windows-occt` plus the
`host/` GUI and runs both CTest trees.
The GUI on every desktop platform is the **`host/` tree** (CMake target `Chudware`,
output binary `chudware.exe`).
Pass/fail state is whatever the latest CI run reports — this page records no pass counts.

## 0. Checkout portability

All Python packages and fixture corpora are referenced by their canonical
`services/...` and `testdata/corpora/...` paths. The repository has no committed symlinks,
so a default unelevated Windows checkout needs no Developer Mode, junction setup,
or `core.symlinks` override.

The managed Git dependency checkout enables long paths for that command only. This
lets Git extract deeply nested test files under `build/windows-occt/_deps` without
changing your Git settings.

## 1. Toolchain

- **Visual Studio 2022 Build Tools** with the *Desktop development with C++* workload
  (MSVC + Windows SDK). Install elevated:
  ```powershell
  winget install Microsoft.VisualStudio.2022.BuildTools --override "--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended --quiet"
  ```
- **CMake ≥ 3.24** (the presets' minimum) and **Ninja** (user scope, no admin):
  ```powershell
  winget install Kitware.CMake Ninja-build.Ninja
  ```
- **ccache** (optional, recommended): when it is on `PATH`, the core and host CMake
  projects compile through it (`core/cmake/Ccache.cmake`), so a fresh or reconfigured
  build tree reuses earlier objects instead of recompiling the engine:
  ```powershell
  winget install Ccache.Ccache
  ```
- **Python 3.14 x64** for the services and developer checks (use the same version as CI):
  ```powershell
  winget install --id Python.Python.3.14 --exact --scope user
  py -3.14 --version
  ```

## 2. Build trees

Every preset configures the repository root (which adds `core/` as a subdirectory) into
`build/<preset>/`:

| Tree | What lives there |
|------|------------------|
| `build/<preset>/bin/` | engine artifacts: `libchudware.dll`, `chudware-hostd.exe`, `polymesh.exe`, test executables |
| `build/<preset>/core/` | the core's registered CTest suite |
| `host\build-windows` | host GUI tree used by `windows-gate.yml` |
| `host\build-win` | host GUI tree used by `scripts/build_windows.ps1`, `release.yml` and `services/installer/build_release.py` (packaging reads `host\build-win\bin\chudware.exe`) |

`libchudware.dll` and `chudware-hostd.exe` are only built when OCCT is on
(`CHUDWARE_WITH_OCCT`), so `windows-core` is a fast core/test build, not a runnable engine
for the GUI. Use `windows-occt` for anything the GUI or packaging consumes.

## 3. Build the C++ core

MSVC's `cl`/`link` are only on PATH inside a developer environment. Use the **x64 Native Tools
Command Prompt for VS 2022** (Start menu), or run `vcvars64.bat` first:

```bat
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
cd /d <repo>
cmake --preset windows-core
cmake --build --preset windows-core
```

Windows portability notes baked into the build:
- `core/CMakeLists.txt` defines `NOMINMAX` and `_USE_MATH_DEFINES` project-wide for MSVC
  (OCCT pulls in `<windows.h>`, whose macros otherwise clobber `std::min`/`std::max`; MSVC
  hides `M_PI` behind `_USE_MATH_DEFINES`). `chudware_cam` and `chudware_firmware` also export
  `_USE_MATH_DEFINES` to their consumers.
- Avoid identifiers such as `near` and `far` in OCCT-facing code: the Windows SDK
  defines them as macros even when `NOMINMAX` is set.
- The JSON-heavy `doc/session.cpp` compiles with `/bigobj` on MSVC so native
  document persistence does not exceed the normal COFF section count.
- The core and host targets link `nlohmann_json` explicitly (no ambient system include on Windows).
- MSVC builds use `/bigobj` for `core/doc/session.cpp` and `host/src/ui/scenarios.cpp`,
  whose generated object sections can exceed the default compiler limit.
- `test_cam` uses `temp_directory_path()` instead of a hardcoded `/tmp`.

## 3b. Build the core WITH the OCCT geometry kernel

```bat
cmake --preset windows-occt
cmake --build --preset windows-occt
```

The presets build without LTO: an MSVC LTCG relink of `libchudware.dll` takes ~9 minutes
and each doc-level test exe ~6, versus 5-35 seconds without it. `release.yml`
turns LTO on when it builds on the owner's machine and off on hosted runners (Microsoft
Store tags and SignPath-signed releases). `-DCHUDWARE_LTO=ON` remains available for local
builds. An existing tree keeps its cached value until reconfigured with
`cmake --preset windows-occt`.

The first configure downloads OCCT 7.9.3 (`core/cmake/ProvisionOCCT.cmake`) and the pinned
BSD-3-Clause Polyhedral-FEA source under `third_party/`.

That build also produces the Polyhedral-FEA driver `polymesh.exe` in `build\windows-occt\bin\`,
beside `libchudware.dll` and `chudware-hostd.exe` (see `docs/reference/HOSTD.md`). To build
against a local Polyhedral-FEA checkout instead of the pin, add
`-DPOLYMESH_SOURCE_DIR=<checkout>` to the configure line (the `build.sh`
`CHUDWARE_POLYMESH_ROOT` env var is the POSIX front end for the same variable); the
configure then prints `Polyhedral-FEA: LOCAL SOURCE <dir> @ <sha>` instead of
`Polyhedral-FEA: PINNED FETCH …`.

## 4. GUI app (`host/`)

```bat
cmake -S host -B host\build-win -G Ninja -DCMAKE_BUILD_TYPE=Release -DCHUDWARE_ENABLE_CEF=OFF
cmake --build host\build-win
```

`scripts/build_windows.ps1` builds the programs the app runs (`chudware_release_programs` from
`windows-occt`, then this host build), without LTO and without the test programs, followed by developer staging and MCP registration when the local
interpreter is present. Every native builder/setup exit code is checked before the next
stage; the script restores its caller's location and compiler environment on success or
failure. Visual Studio environment capture preserves Unicode without a shared temporary
batch file. CI uses the same build trees with `host\build-windows`.

MSVC/Ninja LTO builds run engine-sized links (`libchudware.dll`, `chudware.exe`)
one at a time, while compilation remains parallel. Concurrent engine-sized LTCG links
exhausted the 8 GiB native verification guest (`C1002`/`LNK1257`); an engine link
peaks near 13 GiB. Every test executable is also an LTCG link, of 0.2 to 6 GiB, so
the other links share a second pool sized at configure from physical memory: 16 GiB
kept for an engine link, then one link per 6 GiB, at most one per two logical cores.
Below 28 GiB every link runs alone, as before. Every LTO link runs code generation on
8 threads (`/CGTHREADS:8`, the linker's maximum, against its default of 4), since
the engine link cannot be split; the generated instructions are the same, only their
layout in the file differs. An explicitly supplied
`CMAKE_JOB_POOL_LINK` remains the caller's policy, and existing pool definitions
are preserved. The generated miniz export and embedded firmware-source headers
are content-stable across unchanged configuration, so reconfiguring does not
invalidate their consumers or force an otherwise unnecessary engine relink.

Developer staging (`scripts/stage_windows.ps1`) requires the complete engine/host
binaries and refuses missing prerequisites before changing `dist`. The runtime wheel lock
and offline wheelhouse are optional: it stages them only when both are present, and fails if
only one is (see §5). Without them the dist runs from the `CHUDWARE_PYTHON` venv.
`robocopy` statuses 0–7 are successful; failure statuses are fatal. Staging success is not
qualification of an installed release.

- **`/FI fix_math.h` quoting (fatal C1083).** Under the **Ninja + MSVC** generator a quoted
  force-include path leaks literal quote chars into the filename. `host/CMakeLists.txt` passes
  `/FI${path}` unquoted so Ninja quotes the whole `/FI<path>` token, which `cl` unwraps.
- **Large scenario translation unit (fatal C1128).** The MSVC build applies `/bigobj`
  specifically to `src/ui/scenarios.cpp`; its JSON-heavy real-UI scenarios exceed the
  normal COFF section count.
- **PropertyManager regression linkage.** `test_property_manager` consumes the shared
  field-only implementation and `pm_forms.cpp`, not the entire desktop panel. MSVC's
  `/OPT:REF` does not make unresolved GUI/worker references in that panel linkable.
- **Engine resolution (developer builds).** With `CHUDWARE_DEVELOPER_BUILD`, `cpp_core`
  (`services/worker/cpp_core.cpp`) tries `CHUDWARE_LIBCHUDWARE`, then `libchudware.dll` beside
  the exe, then the repo-relative `build\windows-occt\bin\libchudware.dll` (and a few legacy
  layouts), and sets the DLL directory to the chosen file's folder so OCCT's DLLs resolve.
  Non-developer (release) builds load only the signed-manifest-verified `libchudware.dll`
  beside the exe.
- **Worker fallback.** On the in-process backend `AppState::tryStartWorker()` tries the
  managed worker first on every desktop platform (the shared daemon serves worker calls
  itself, so the GUI starts none there); if it cannot start, it falls back to the in-process
  `cpp_core().ensureLoaded()` engine, whether or not a managed runtime is installed. CI's
  Windows GUI smoke forces that path (`CHUDWARE_WORKER_BIN` pointed at a missing file,
  `CHUDWARE_ENGINE_DAEMON=0`, `CHUDWARE_LIBCHUDWARE` = the job's
  `build\windows-occt\bin\libchudware.dll`) and requires the `CHUDWARE_SHOT=m1` scenario to
  succeed; without any library, `m1` must exit 1 and `chat` must still capture.
- **Graphics qualification.** Headless captures still require a working OpenGL 3.3 core
  WGL driver. A VM without WGL support exits before rendering; a successful C++ build
  does not prove the desktop surface. An isolated per-application software driver can
  exercise that surface, but does not qualify hardware GPU performance or become part
  of the shipped runtime. The M1 capture must adopt the saved mesh on reopen rather
  than report success from an intact feature tree while photographing an empty viewport.
- **Console windows.** `chudware.exe` links as a GUI-subsystem binary
  (`WIN32_EXECUTABLE`, entry `mainCRTStartup`), so Explorer, taskbar, Start and
  file-association launches open no console. Standard handles a parent redirected (pipes,
  files: Python helpers, CI) are inherited unchanged; a launch from an interactive shell
  attaches that shell's console so CLI modes still print there, but the shell does not
  wait for the process — redirect its output or use `Start-Process -Wait` when a script
  needs the exit code. Child processes the host or hostd start
  (provisioning, workers) use `CREATE_NO_WINDOW` or `DETACHED_PROCESS`. hostd starts an
  interpreter worker (`CHUDWARE_PYTHON`) with a hidden console rather than detached,
  because a venv `python.exe` launcher re-spawns the base interpreter without console
  flags and that child would otherwise open a visible console; compiled workers stay
  `DETACHED_PROCESS`.
- **Notification-area icon.** `chudware-hostd` shows the app icon (embedded from
  `assets/app.ico` by `core/hostd/hostd.rc`) in the notification area while it runs; the
  tooltip and menu header report its status, and the menu's **Quit hostd** drains it.
  `CHUDWARE_HOSTD_TRAY=0` disables it.
- **Text encoding.** Python's Windows default text encoding is the ANSI code page
  (cp1252), not UTF-8. Service code must pass `encoding="utf-8"` to `open()`,
  `Path.read_text()` and `Path.write_text()`; a role card with one non-cp1252 byte
  otherwise fails every agent turn with `UnicodeDecodeError: 'charmap' codec`. Output of
  outside programs takes `encoding="utf-8", errors="replace"`, not `text=True`: an MCP
  server that another client starts has no UTF-8 mode. The host
  and hostd also start Python workers with `PYTHONUTF8=1`, so subprocess text pipes and
  the Python children those workers start use UTF-8 as well.
- **Code page.** Every Chudware executable, tests included, embeds
  `cmake/chudware.utf8.manifest`, which makes UTF-8 the process code page on Windows 10
  1903 and later. UTF-8 strings therefore work in `fopen`, `std::ifstream`,
  `std::filesystem::path`, `getenv` and Win32 `A` calls. `libchudware.dll` uses the code page
  of the program that loads it, so load it only from a program that has the manifest.
- **glad** lives at `extern/glad` (vendored, compiled directly into the target).

## 5. Python runtime and tests

Development uses a plain virtual environment installed from `requirements.txt`:

```powershell
py -3.13 -m venv .venv-mcp
.venv-mcp\Scripts\python -m pip install -r requirements.txt pytest pytest-timeout
$env:CHUDWARE_PYTHON = "$PWD\.venv-mcp\Scripts\python.exe"
.venv-mcp\Scripts\python -m pip check
.venv-mcp\Scripts\python scripts\mcp_runtime_audit.py --deps-only
```

`CHUDWARE_PYTHON` tells the build and staging scripts which interpreter hosts the
Python services. On POSIX the equivalent is `python3 -m venv .venv-mcp &&
.venv-mcp/bin/python -m pip install -r requirements.txt`. Optional browser binaries and
simulation tools keep their explicit provisioning commands; dependency setup never
silently downloads or builds them.

Native Windows Python cannot run `scripts/testbox.py` because it imports POSIX
`fcntl`. Windows suites run in the `windows-gate` workflow instead: it builds
`windows-occt` without LTO and runs `scripts/test_lite.py --suite <names>` natively, which
builds the suites' targets in `build/windows-occt`, runs their CTest labels from
`build/windows-occt/core`, and runs their pytest files against `libchudware.dll` and
`chudware-hostd.exe` from that tree. `WINDOWS_SUITES` in the workflow lists the suites it
runs that way; that step is reported without failing the job until its pytest files pass
on a hosted runner. The job fails on the steps after it, which run every core CTest and
the host GUI CTest, the same tests `release.yml` requires. The same command runs on a Windows developer host
(`--dry-run` shows the plan first).

### Launch a developer build with the service runtime

After building and provisioning above, run from the checkout root in PowerShell:

```powershell
$env:CHUDWARE_REPO = (Get-Location).Path
$env:CHUDWARE_PYTHON = "$PWD\.venv-mcp\Scripts\python.exe"
& $env:CHUDWARE_PYTHON -m services.agent.omp_runtime ensure
if ($LASTEXITCODE -ne 0) { throw "OMP provisioning failed" }
& .\dist\Chudware\chudware.exe
```

`ensure` uses your official `omp` install (`%LOCALAPPDATA%\omp\omp.exe` or `omp` on
`PATH`), installs the latest release from omp's build service when there is none, and
updates one older than Chudware supports. Set `CHUDWARE_OMP_BIN` only to pin an exact
binary. Provider login is a separate user action in Settings; provisioning does not
authenticate or send a prompt. These environment variables apply to this shell and its
children, not every application on the machine. Keep the checkout root as `CHUDWARE_REPO`
when running a staged developer build so Python services resolve from the complete source tree.

A launch from Explorer, the taskbar, or Start inherits only the persisted environment. To
run a developer build that way, store the same three variables at user scope (for example
`[Environment]::SetEnvironmentVariable("CHUDWARE_PYTHON", $env:CHUDWARE_PYTHON, "User")`).
`chudware-hostd` is a shared daemon that outlives the GUI; stop it with
`chudware-hostd.exe --stop` after rebuilding so the next launch starts the new binary.

### Optional: offline wheelhouse mode

Maintainers who need a hash-pinned, index-free runtime can prepare one with
`scripts/prepare_runtime_wheels.py`: its `candidate` step writes an unapproved review
document, and after the operator reviews and approves it, `prepare` emits a bundle with
`RUNTIME_WHEELS.lock` and a matching `wheelhouse/`. With that bundle,
`services/installer/provision.py --wheelhouse <dir>` (POSIX front end:
`CHUDWARE_WHEELHOUSE=<dir> scripts/provision_venv.sh`) installs only verified local wheels with
`--no-index --no-deps --require-hashes --only-binary=:all:`, and
`scripts/stage_windows.ps1` copies the lock and wheelhouse into `dist`. This is optional
hardening; the default developer flow above does not need it.

The wheelhouse regression smoke uses synthetic wheel ZIPs, temporary venvs and a
loopback-only fake index; run the isolated `infra` suite from a supported POSIX host.

Installed releases use compiled worker/MCP sidecars and do not provision Python; the build
interpreter must import `packaging/requirements-release.txt` for those sidecars (see
`PACKAGING_WINDOWS.md`). Native engine regression coverage is CTest in
`build/<preset>/core`.

## Troubleshooting / gotchas

- **`cl` / `cmake` "is not recognized"** — MSVC isn't on `PATH` in a normal shell. Build from the
  **x64 Native Tools Command Prompt for VS 2022** (Start menu) or run `vcvars64.bat` first.
- **`freecad_parity`** — historically this ctest case differed between MSVC and GCC on
  the point-on-ellipse solver case. Check the latest Windows CI row before treating a failure
  there as a new regression.
- **pip cache deserialization / missing unpacked metadata** — if a fresh venv encounters
  `Cache entry deserialization failed` or a missing `pip-unpack-...\*.metadata`, retry
  the install with `--no-cache-dir`. Do not delete another environment or its package
  cache. Transient DNS/TLS failures are download failures, not missing package versions;
  preserve the pinned requirements and SDK SHA-256 checks when retrying.
