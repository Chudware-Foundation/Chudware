# Windows packaging

Windows release builds run in the `windows` job of `.github/workflows/release.yml` on a
GitHub-hosted `windows-2025` runner. The release payload is **source-free and signed**:
`services.installer.build_release` stages compiled binaries only, writes
`payload-manifest.v1.json`, verifies an Ed25519 payload signature, then invokes Inno Setup
and the optional Authenticode hook. The installer filename and the binary's `--version` come
from the same generated version header.

## Components

- **Core** — `windows-occt` preset → `build\windows-occt\bin\` (`libchudware.dll`,
  `chudware-hostd.exe`); see `docs/reference/BUILD_WINDOWS.md`.
- **Host GUI** — `host\build-win\bin\chudware.exe` plus the CMake-staged runtime beside it
  (CEF files, `assets\`, `locales\`, `chudware-uninstall-helper.exe`). `release.yml` builds
  into `host\build-win`.
- **Sidecars** — `packaging/windows/build_sidecars.ps1` stages one `sidecars\` folder:
  `chudware-worker.exe` and `chudware-mcp.exe` (one small launcher, `packaging/launcher/`,
  under both names) beside the CPython DLLs, and `sidecars\python`, the pinned
  python-build-standalone runtime (`packaging/python-runtime.lock.json`) with
  the packages of `packaging/requirements-runtime.lock` installed and Chudware's own
  modules as bytecode only (`packaging/stage_python_runtime.py`). The launcher embeds the
  interpreter and runs `services/compiled_entry.py`. The script also stages the trusted
  `omp_extension.ts` and generates the protected prompt/role assets. It needs a release
  Python with the build's packages installed (`packaging\python_lock.py install --tools`), CMake
  and the MSVC x64 toolset, and host/hostd trees configured with
  `-DCHUDWARE_DEVELOPER_BUILD=OFF`.
- **`services/installer/build_release.py`** — copies the GUI runtime tree (rejecting source,
  `.pdb`, test binaries and symlinks), the required `chudware-hostd.exe`, the `sidecars\`
  folder,
  `chudware-uninstall-helper.exe`,
  `install.ps1`, the repository-root `LICENSE` and `THIRD_PARTY_NOTICES.md` into
  `<out>\Chudware\`, then writes and verifies the payload manifest.
  `--prepare-signing --payload-only` emits the signing preimage; `--finalize-signing <sig>`
  (or `--payload-signature`) verifies the signature and, unless `--payload-only`, compiles
  `dist\Chudware-Setup-<version>-x86_64.exe`. `--msi-out <dir>` also builds the MSI there
  (`build_msi.py`, below) while Inno Setup compiles, which is how the release job runs both.
  `--zip` additionally keeps `Chudware-release.zip`. Staging copies and payload hashing run
  on several threads; every file is still hashed and re-checked after each compile.
- **`packaging/windows/chudware.iss`** — compresses with LZMA2 in independent blocks on
  several threads (`LZMANumBlockThreads`) in a separate process, presents the MIT `LICENSE`, installs per-user under
  `%LOCALAPPDATA%\Programs\Chudware` as a byte-for-byte copy of the verified payload, and on
  uninstall runs the hash-checked native `chudware-uninstall-helper.exe`. It does **not** run
  `install.ps1` or any Python provisioning. After copying it runs
  `sidecars\chudware-worker.exe --module prewarm` (hidden, as the installing
  user) so the first launch is not where the setup happens: the worker's service modules load, the copilot runtime (omp) is installed at its official location
  (`services/agent/omp_runtime.py` `prepare()`) and `services/installer/tool_setup.py`
  installs every helper program. It starts no new download after 45 minutes and stops after
  75; the app finishes whatever is left at its next start. A silent install passes
  `--skip-tools`: it stops after 15 minutes and leaves the helper programs to the app. A
  silent install over an existing one is the in-app updater: it skips this setup, so the app
  comes back sooner and finishes it in the background.
- **`packaging/windows/chudware.wxs`** — the per-machine MSI, built by
  `services/installer/build_msi.py`. Needs WiX 5 and two extensions:
  `wix extension add --global WixToolset.UI.wixext/5.0.2` and
  `WixToolset.Util.wixext/5.0.2`. It runs the same first-use setup as the installing user,
  except when the SYSTEM account deploys it; then the app does it at each user's first start.
- **Branding** — both installers use `assets/app.ico` and the wizard art in
  `packaging/windows/branding/`, which `assets/make_logo.py` draws, and register the file
  types listed in `services/installer/setup_file_assoc.py`.
  `packaging/windows/smoke_installers.py` compiles both around a stub payload; the
  `windows-gate` workflow runs it on every push.
- **Developer path (not used by the packaged installer)** — `services/installer/install.ps1`
  provisions a managed Python venv from an unpacked payload that carries a reviewed offline
  wheelhouse and `extern/python/RUNTIME_WHEELS.lock` (produced by a maintainer with
  `scripts/prepare_runtime_wheels.py`; neither is in the repository), then registers MCP
  clients. Missing identities fail closed. For source development use a plain venv instead:
  `py -3.13 -m venv .venv-mcp; .venv-mcp\Scripts\python -m pip install -r requirements.txt`,
  then set `CHUDWARE_PYTHON` to `.venv-mcp\Scripts\python.exe`.
  `services/installer/uninstall.ps1` only launches the registered OS uninstaller.

## Prerequisites on the Windows build host

1. Visual Studio Build Tools with the MSVC x64 toolchain, CMake ≥ 3.24 and Ninja.
2. A release Python venv (`CHUDWARE_RELEASE_PYTHON`, else `.venv\Scripts\python.exe`) prepared
   with `<venv python> packaging\python_lock.py install --tools`. Optionally set
   `CHUDWARE_WHEELHOUSE` (reviewed offline wheelhouse) and `CHUDWARE_BASE_PYTHON` (separate
   base interpreter); `build_sidecars.ps1` then authenticates the venv against
   `extern/python/RUNTIME_WHEELS.lock` before compiling.
3. [Inno Setup 6](https://jrsoftware.org/isinfo.php), with `ISCC.exe` on `PATH` or its full
   path in `ISCC`.
4. The release key id/public key for payload signing, and for Authenticode the certificate and
   Windows SDK `signtool.exe` described in [SIGNING.md](SIGNING.md).

## Build

From an x64 Native Tools PowerShell (mirrors the `windows` job of `release.yml`):

```powershell
cmake --preset windows-occt -DCHUDWARE_DEVELOPER_BUILD=OFF
cmake --build --preset windows-occt
ctest --test-dir build\windows-occt\core --output-on-failure
cmake -S host -B host\build-win -G Ninja -DCMAKE_BUILD_TYPE=Release -DCHUDWARE_LTO=ON -DCHUDWARE_DEVELOPER_BUILD=OFF
cmake --build host\build-win
ctest --test-dir host\build-win --output-on-failure
$sidecars = Join-Path $env:TEMP "chudware-release-sidecars"

powershell -ExecutionPolicy Bypass -File packaging\windows\build_sidecars.ps1 `
  -OutputDir $sidecars -HostBinary host\build-win\bin\chudware.exe `
  -HostdBinary build\windows-occt\bin\chudware-hostd.exe

python -m services.installer.build_release --prepare-signing --payload-only --out dist `
  --worker-bin $sidecars\sidecars\chudware-worker.exe `
  --mcp-bin $sidecars\sidecars\chudware-mcp.exe
# sign dist\payload-manifest.v1.preimage (packaging/ci_sign.py or sign_release.py), then:
python -m services.installer.build_release --finalize-signing .\payload.sig `
  --release-public-key .\release-public.pem --out dist
# -> dist\Chudware-Setup-<CHUDWARE_VERSION>-x86_64.exe
```

`--host-bin`/`--hostd-bin` default to `host\build-win\bin\chudware.exe` and the first existing
`build\windows-occt\bin\chudware-hostd.exe` (then `windows-core` and legacy layouts).
Do not pass `/DAppVersion` manually. The Inno script has no placeholder default and refuses
to compile unless `build_release.py` supplies the version read from the generated header.
The finalization example assumes the signer supplied `payload.sig` and the matching
public-key PEM at `release-public.pem`; these are operator-provided inputs, not files
generated by the build. The commands show the packaging tree, not evidence of a successful
Windows build or install.

## Microsoft Store releases

The Store signs certified MSIX packages and delivers updates. The separate EXE and
MSI still have their own signing requirements. The MSIX keeps a signed Chudware
payload under `Chudware\`, with package metadata and logos outside that directory.

That payload is built for the Store only. Its browser is the system's WebView2 Runtime
([design](../design/webview2.md)), because Store policy 10.2.1 rules out a bundled
Chromium that falls behind. The host is configured with `-DCHUDWARE_ENABLE_CEF=OFF
-DCHUDWARE_ENABLE_WEBVIEW2=ON`, `collect_licenses.py` runs without `--cef-dir`, and
`build_release.py --no-bundled-browser` fails if any CEF file or `locales\` is
present. Without that flag a payload that lacks a CEF file fails, as before. Stable and
beta payloads contain CEF, so they are never packed as MSIX. Windows package identity disables the standalone
updater and recovery. The startup integrity check still authenticates the signed payload
manifest, but inside the package it leaves the per-file hashes to Windows: the MSIX
declares `uap10:PackageIntegrity` content enforcement, so the OS checks each file against
the package's signed block map. That saves a ~6 s re-hash of the payload in both the GUI
and hostd at every Store launch. A `Full` check, and any copy outside the package, still
hashes every file.

The runtime's Python bytecode is one file, `sidecars\python\code.bin`, that
`packaging/launcher/chudware_code.py` imports from (Linux releases use it too). The payload
manifest lists it as a `library`, so it is part of the start check. Windows checks
every file of the package when it is first opened, so a worker that opened more than a
thousand `.pyc` files could take tens of seconds to start after an install. Add no step that
puts loose `.pyc` files back. Fewer files also make the package quicker to build, install and
update.

The app also tells the user about a Store update instead of waiting for the Store to close it.
`host/src/update/store_update_windows.cpp` asks the Store at launch and once a day, has it
download the package, and then offers "Restart to update" in a dialog, in the title bar, in the
status bar and in About. The restart goes through the usual save prompts, the Store installs the package, and
`chudware-update-helper.exe` opens Chudware again with the document that was in front; it runs from
a temporary copy, because Windows ends every program of a package it updates. If the user turned the Store's
automatic updates off, or the connection is metered, the download waits for that restart. Only a
copy that the Store installed can do this: a package installed by hand is never offered updates,
so the Store part can only be tried between two versions that are live in the Store or in a
private flight.

### One-time setup

1. Use [free Store enrollment](https://storedeveloper.microsoft.com/) and complete
   the publisher verification. In Partner Center, go to **Apps & games → New product
   → MSIX or PWA app**. Check and reserve **Chudware**. If the name is unavailable,
   update both display names in `packaging/windows/AppxManifest.xml` to the approved
   name before building.
2. Open **Product management → Product identity**. Copy the exact values below into
   GitHub **Settings → Secrets and variables → Actions → Variables**. These are
   package metadata. No Microsoft account credentials are needed in CI.

| Partner Center value | Repository variable |
| --- | --- |
| Package/Identity/Publisher (including `CN=`) | `MS_STORE_PUBLISHER` |
| Package/Properties/PublisherDisplayName | `MS_STORE_PUBLISHER_DISPLAY_NAME` |
| Package/Identity/Name | `MS_STORE_PACKAGE_NAME` |

Store tags need all three. Keep the same product and identity for updates. Chudware's Store ID is `9P8G3S42SP5W`.

For a Store build, push a tag such as `v0.3.2-store.1` from a reviewed
commit containing the Store workflow. This builds version `0.3.2` with its
own signed payload. It runs no tests: start the Windows gate on the tag by hand
(`gh workflow run windows-gate.yml --ref <tag>`) unless that commit has already passed. It skips standalone installers, the browser
image and GitHub publication. It builds with LTO on the same machine as a normal
release, then `store-check.yml` installs a signed copy on a clean hosted machine, starts
it, uninstalls it and runs the Windows App Certification Kit. The `store-check-report`
artifact holds the results; run the workflow by hand to check an earlier run's package.
To check that installed copies update, run it by hand with `update-from` set to the release run
of the version that is live in the Store: it installs that package, starts it, updates it in
place and checks that the new version starts and keeps the user's data (`store-update-report`).
The suffix numbers attempts before submission.
Use a new patch version after uploading a package to Partner Center.

Windows redirects a packaged app's AppData. Helpers that unpack into AppData must therefore be
started with `core/util/packaged_spawn.h`, or they run outside the package and cannot find
their own files.

### Per release

1. Push a `vA.B.C-store.N` tag. It produces MSIX
   version `(A+1).B.C.0` (for example, `v0.3.2-store.1` becomes `1.3.2.0`). This keeps the
   first component positive and the last reserved for the Store. Stable and beta tags do
   not produce an MSIX. Increment the release version for every new submission.
2. Download the **microsoft-store-msix** artifact from the Actions run within
   30 days and extract the ZIP. The unsigned `.msix` is a Partner Center upload.
   Keep it out of public downloads. The workflow never submits or publishes it.
3. Before submitting, follow the [MSIX readiness checklist](https://learn.microsoft.com/en-us/windows/apps/publish/store-readiness-checklist).
   Read the `store-check-report` of the run. Then check by hand on an isolated Windows machine
   background setup at first launch (pause and resume it from the status bar), standard-user launch, offline modeling, opening and
   saving a sample STEP+ file, hostd and worker startup, optional features, upgrades
   and uninstall. Confirm there is no GitHub self-update. The SDK test in
   `services/installer/test_build_msix.py` only packs and unpacks a fixture.
4. Start a submission for the reserved product, upload the original MSIX and
   review pricing, markets, age ratings, system requirements, listing and privacy
   disclosures. Use real screenshots of sample projects. Check the published
   [privacy policy](https://chudware.com/legal/privacy/) and disclose optional
   provider data transfers and runtime downloads. Review the release schedule
   before submitting for certification.

The package icons are in `packaging/windows/StoreAssets` (one file per size Windows asks for)
and are drawn by `assets/make_logo.py`, like every other form of the logo; run it after
changing the mark. Its `make_store_listing()` draws the poster, box art and tile icons that
are uploaded by hand under **Store listings**.

Suggested certification notes for `runFullTrust`

> Chudware is a native Win32 CAD application. It opens and saves local engineering
> documents, renders with OpenGL, and launches a bundled local geometry daemon and
> worker processes. These run as the signed-in user. Basic modeling needs no
> account. To test, create a sketch, draw a closed rectangle, extrude it, then
> save and reopen the model. Online AI features are optional.

After certification and publication, give IT the Store product link, Store ID
and publisher name. An Intune administrator can look up the product under
[Microsoft Store app (new)](https://learn.microsoft.com/intune/app-management/deployment/add-microsoft-store)
and assign it to a pilot group. Review outbound services and optional AI use with
IT before using company documents. Store certification does not qualify CAD
results for engineering use.

## Verification checklist (run once on a real Windows box)

- [ ] `dist\Chudware-Setup-<version>-x86_64.exe` runs without error and completes; the
      installed tree under `%LOCALAPPDATA%\Programs\Chudware` matches
      `payload-manifest.v1.json` (no source, no `.pdb`).
- [ ] `%LOCALAPPDATA%\Programs\Chudware\chudware.exe` launches with no Python installed on the
      machine (the worker, MCP server and engine are compiled payload files).
- [ ] The Start Menu has "Chudware" and "Uninstall Chudware" entries.
- [ ] Uninstalling via "Apps & Features" runs `chudware-uninstall-helper.exe`, removes the
      manifest-owned files, and refuses (removing nothing) if the helper was modified.
- [ ] Uninstalling also removes `%APPDATA%\Chudware\tools`, downloaded updates and update
      backups (`updates` under `%APPDATA%\Chudware` and `%LOCALAPPDATA%\Chudware`) and
      `%LOCALAPPDATA%\Chudware\cache`. Settings, chats and projects stay.
- [ ] Developer path only: `install.ps1` from an unpacked payload provisions
      `%APPDATA%\Chudware\runtime\venv` and `python -m services.installer.provision --check`
      reports `"ready": true`.

## Engine-host daemon (chudware-hostd) — Windows validation checklist

The Windows backend uses named pipes, Job Objects and an owner-private exclusive
file handle for single-instance admission; the retired public named mutex is not
authority. It is a required release payload file. CI's daemon-disabled GUI smoke
(`CHUDWARE_ENGINE_DAEMON=0`) does not exercise it, so the checklist below is the
installed-runtime acceptance gate.

The platform sources include `services/ipc/ipc_transport_win.cpp`,
`services/ipc/ipc_discovery_win.cpp`, `core/hostd/child_supervisor_win.cpp`,
`core/hostd/worker_bridge.cpp` and `services/mcp/daemon_bridge.py`. The checklist
below remains the installed-runtime acceptance gate, not a claim that every
manual scenario has passed.
Use an isolated developer-build instance key, or an isolated install path for a
release build (which ignores key overrides). Only terminate the daemon and children
started for that validation. A running user session is not a test fixture.

### Build

- [ ] `cmake --build --preset windows-occt --target chudware-hostd` succeeds with MSVC and the
      `_win.cpp` files compile without signed/unsigned or handle-cast warnings (treat any as a
      review miss, not noise).
- [ ] `chudware-hostd.exe --version` prints the build id. `--status` with no daemon prints
      "no running instance" and exits 1.

### Daemon lifecycle

- [ ] Run `chudware-hostd.exe --foreground` in one terminal. Second terminal:
      `chudware-hostd.exe --status` returns JSON with `state`, `pid`, `children`.
      Task Manager shows exactly ONE chudware-hostd.exe.
- [ ] Start a second `chudware-hostd.exe --foreground`: it must exit 0 immediately
      (private file-lock claim lost), leaving the first serving.
- [ ] `chudware-hostd.exe --stop` drains and exits the daemon; the pipe name disappears
      (`Test-Path \\.\pipe\chudware-hostd-<SID>-<key>` in PowerShell goes $false).
- [ ] Idle exit: start the daemon with `CHUDWARE_HOSTD_LINGER_SECS=5`, connect nothing —
      it exits on its own within ~6 s and the log (`%APPDATA%\Chudware\logs\hostd.log`)
      says "idle ... exiting".

### MCP client (daemon_bridge.py pipe transport)

- [ ] `set CHUDWARE_ENGINE_DAEMON=1`, start a Claude Code session with the Chudware MCP
      server; a `new_part` + `add_features` round trip works, and Task Manager shows the
      engine (OCCT memory) inside chudware-hostd.exe, NOT the python MCP process.
- [ ] Dual-client race: launch two MCP sessions simultaneously from a state with no
      daemon — exactly one chudware-hostd.exe results; both sessions' calls succeed.
- [ ] Kill chudware-hostd.exe in Task Manager mid-session; the next MCP call reconnects
      (respawn + one retry) and succeeds after the engine reloads.

### Job containment (KILL_ON_JOB_CLOSE + breakaway-denied fallback)

- [ ] agent child containment: `agent_spawn` a `powershell -c sleep 600`, then kill the
      DAEMON with Task Manager (hard kill, not --stop). The powershell child must die
      immediately (its Job Object's last handle closed -> KILL_ON_JOB_CLOSE). This is the
      PDEATHSIG-analog acceptance test.
- [ ] `agent_stop` (non-forced) terminates the child ~5 s later (grace timer -> job
      termination; there is no SIGTERM analog on Windows — expected).
- [ ] Breakaway-denied recipe: wrap the spawning client in a deny-breakaway
      KILL_ON_JOB_CLOSE job and confirm the documented degraded mode. PowerShell wrapper
      (run as admin not required):

      ```powershell
      # jobwrap.ps1 — approximates Claude Code's job containment:
      # create a job with KILL_ON_JOB_CLOSE and WITHOUT LimitBreakawayOk,
      # assign a child cmd.exe to it, and from THAT cmd run the MCP client.
      $cs = @"
      using System; using System.Runtime.InteropServices;
      public static class J {
        [DllImport("kernel32")] public static extern IntPtr CreateJobObject(IntPtr a, string n);
        [DllImport("kernel32")] public static extern bool SetInformationJobObject(IntPtr j, int c, ref JOBOBJECT_EXTENDED_LIMIT_INFORMATION i, int l);
        [DllImport("kernel32")] public static extern bool AssignProcessToJobObject(IntPtr j, IntPtr p);
        [StructLayout(LayoutKind.Sequential)] public struct JOBOBJECT_BASIC_LIMIT_INFORMATION { public long a,b; public uint LimitFlags; public UIntPtr c,d; public uint e,f,g,h; }
        [StructLayout(LayoutKind.Sequential)] public struct IO_COUNTERS { public ulong a,b,c,d,e,f; }
        [StructLayout(LayoutKind.Sequential)] public struct JOBOBJECT_EXTENDED_LIMIT_INFORMATION { public JOBOBJECT_BASIC_LIMIT_INFORMATION Basic; public IO_COUNTERS Io; public UIntPtr p1,p2,p3,p4; }
      }
      "@
      Add-Type -TypeDefinition $cs
      $job = [J]::CreateJobObject([IntPtr]::Zero, $null)
      $info = New-Object J+JOBOBJECT_EXTENDED_LIMIT_INFORMATION
      $info.Basic.LimitFlags = 0x2000   # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, no BREAKAWAY_OK (0x800)
      [J]::SetInformationJobObject($job, 9, [ref]$info, [Runtime.InteropServices.Marshal]::SizeOf($info)) | Out-Null
      $p = Start-Process cmd -PassThru -ArgumentList '/k','title jobbed-shell'
      [J]::AssignProcessToJobObject($job, $p.Handle) | Out-Null
      Write-Host "jobbed shell pid $($p.Id) — run the MCP client from that window; close THIS PowerShell to kill the job"
      while ($true) { Start-Sleep 5 }   # keep $job handle alive
      ```

      Inside the jobbed cmd, trigger a daemon spawn (python -c "from services.mcp import
      daemon_bridge; daemon_bridge.client().call('ping')"). Expect: the loud
      "job breakaway denied" warning on stderr, the daemon still comes up and serves,
      and closing the wrapper PowerShell (job handle drop) kills daemon + children.
      Then verify the next client cleanly respawns a daemon.
- [ ] GUI-first durability: start the GUI (never jobbed) with CHUDWARE_ENGINE_DAEMON=1
      first, then agent sessions; killing the agent sessions leaves the daemon alive.

### Pipe security

- [ ] Squat resistance: pre-create the pipe name from another (same-user) process
      (`[System.IO.Pipes.NamedPipeServerStream]::new("chudware-hostd-<SID>-<key>")`) and start
      the daemon — it must FAIL loudly at listen() (FILE_FLAG_FIRST_PIPE_INSTANCE), not
      silently coexist.
- [ ] Spoof resistance: with the squatter serving instead of a real daemon, a client
      connect must be REFUSED ("pipe server identity mismatch" requires a different-user
      squatter; same-user squatters pass the SID check by design — confirm the error path
      with a second Windows account or a service-hosted squatter).
- [ ] DACL: `[System.IO.Pipes.NamedPipeClientStream]` connect from a DIFFERENT user
      account fails with access denied.

### Uninstall hygiene

- [ ] With no children active, `chudware-hostd.exe --stop` drains the validation daemon.
      With a validation child active, bare `--stop` refuses; `--stop --force` stops that
      child and the validation daemon. Do not force-stop unrelated/user instances.

## Installer integration — verification checklist

Current wiring: `build_release.py` requires and stages
`chudware-hostd.exe` (never its `.pdb`); the `.iss` sets `CloseApplications=yes`; the developer
`install.ps1` stops install-dir daemons (`--stop --force`, then an image-path-scoped
`taskkill`) and `register_mcp.py --hostd-bin` pins `CHUDWARE_HOSTD_BIN` in the MCP server env.
See `docs/reference/HOSTD.md` for the daemon reference.

- [ ] `build_release` staging: `dist\Chudware\` contains `chudware-hostd.exe` and
      `payload-manifest.v1.json` lists it; staging fails outright when the daemon binary is
      missing.
- [ ] Fresh install: `dist\Chudware-Setup-<ver>-x86_64.exe /VERYSILENT` completes;
      `%LOCALAPPDATA%\Programs\Chudware\chudware-hostd.exe --version` prints the build id.
- [ ] Developer `install.ps1` path: the `chudware` entry in `~\.claude.json` (and Claude
      Desktop config) has `env.CHUDWARE_HOSTD_BIN` = the installed exe path.
- [ ] Shared daemon: launch the GUI with `CHUDWARE_ENGINE_DAEMON=1`, then an MCP session —
      Task Manager shows ONE `chudware-hostd.exe`, image path under the install dir.
- [ ] Upgrade-over-running-daemon: with the installed daemon serving, re-run the installer —
      Restart Manager / the daemon stop path releases it, the payload copy succeeds (no
      locked-file errors), and a dev-tree `chudware-hostd.exe` running simultaneously from the
      repo is NOT killed.
- [ ] `/VERYSILENT` install → `--status` OK → silent uninstall
      (`"%LOCALAPPDATA%\Programs\Chudware\unins000.exe" /VERYSILENT`): no
      `chudware-hostd.exe` remains and the install dir is removed.
- [ ] `CloseApplications=yes`: run the installer while `chudware.exe` is open — Restart
      Manager prompts/handles it instead of failing the file copy.

## Known constraints

- **The packaged installer does not provision Python.** Release installs run the compiled
  payload; only the developer `install.ps1` path needs Python and `provision.py`.
- **Chudware is MIT-licensed.** Inno Setup shows the repository-root `LICENSE` before
  installation; the payload also carries `LICENSE` and `THIRD_PARTY_NOTICES.md`.
- **Installers are one-click and complete**
  ([rule](../../AGENTS.md#releases-one-click-install-everything-included)). `Setup.exe` and
  the MSI run `chudware-worker.exe --module prewarm` before they finish. It installs the
  copilot runtime and every program in `services/installer/tools.lock.json`: downloaded from
  the program's own project, checked against its pinned SHA-256, unpacked into
  `%APPDATA%\Chudware\tools`, and tried once. No third-party installer runs, nothing needs
  administrator rights, and PATH, the registry and the user's own copies stay untouched.
- **What setup could not finish, the app finishes.** The worker continues setup at start, which
  covers an offline or silent install and an MSI deployed by the SYSTEM account. The status bar
  shows it and can pause it.
- **The Microsoft Store version sets itself up at first launch.** Windows runs no package code
  during that install, so the app does the whole setup in the background: it downloads the
  copilot runtime and the helper programs, about 3 GB and 11.4 GB on disk, automatically and
  without asking. The status bar shows the progress and can pause it, which creates
  `%APPDATA%\Chudware\tools\setup-off`. `packaging/windows/check_store_package.ps1` checks that
  setup finishes by itself after the first start.
- **Managed machines.** `CHUDWARE_NO_AUTO_SETUP=1` turns setup off in the installers and in the
  app.
