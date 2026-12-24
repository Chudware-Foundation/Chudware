# Deploying Chudware in a controlled environment

For administrators who handle export-controlled technical data (ITAR, EAR), CUI or other
restricted designs. It covers how to keep that data on machines you control, and what
Chudware does not do for you.

> Chudware is not certified, authorized or FIPS-validated, and installing it does not make an
> organization compliant. Whether a deployment meets your obligations is for your export
> counsel and security officer to decide. This page gives them the facts.

## The short version

1. Install the MSI from an account with administrator rights, with updates and automatic
   setup off.
2. Block outbound network traffic in the firewall. **This is the only control that keeps designs
   on the machine: Chudware has no setting or policy that blocks its network access.**
3. Set the `DisableAgentShell` policy, so the Copilot cannot run programs of its own choosing.
4. If you want the Copilot, run its model on the same computer.
5. Install updates yourself, after your own approval.

## 1. Install without internet use

```powershell
msiexec /i Chudware-<version>-x86_64.msi /qn NOUPDATECHECK=1
[Environment]::SetEnvironmentVariable("CHUDWARE_NO_AUTO_SETUP", "1", "Machine")
```

- `NOUPDATECHECK=1` turns the automatic update check off for the machine. **Check now** in
  the About window still works, unless the firewall blocks it.
- `CHUDWARE_NO_AUTO_SETUP=1` stops the app downloading helper programs (KiCad, OpenFOAM,
  CalculiX, LibreOffice and others) and stops background updates of the Copilot runtime.
  Set it before the first start.
- [Check the file](#check-a-download) before you install it. The Windows installers do not
  carry an Authenticode signature yet, so allow them by hash in AppLocker or App Control.

**Helper programs on an offline machine.** Let setup finish on a connected reference machine
of the same Chudware version, scan the result, then copy `%APPDATA%\Chudware\tools` to the same
place in each user's profile. The versions and SHA-256 hashes setup used are in
`services/installer/tools.lock.json`. Programs already installed on the machine are used where
found. A feature whose program is missing says so; the rest of the app works.

**The Copilot runtime** is a separate program (`omp`) in `%LOCALAPPDATA%\omp`. Copy it the same
way, or point `CHUDWARE_OMP_BIN` at your approved copy, which Chudware then never updates.
Unless you set the `CopilotRuntimeVersion` policy below, Chudware installs the newest version
and updates it by itself.

### Check a download

Releases after 0.3.10 can be checked in two independent ways, and list what is in them. Do this
on a connected machine, then carry the approved files over.

**1. The file is the one Chudware released.** `SHA256SUMS` lists every file on the release page,
and `SHA256SUMS.sig` signs that list with Chudware's release key. Save this public key once as
`chudware-release.pem`, from a copy of this page you trust, not from the release you are checking:

```text
-----BEGIN PUBLIC KEY-----
MCowBQYDK2VwAyEA10NNxn9NbhHNTIztm167zPLhR3tZSdUtdoW2ykOgEPY=
-----END PUBLIC KEY-----
```

With OpenSSL 3 (on Windows, Git for Windows includes it):

```bash
openssl pkeyutl -verify -pubin -inkey chudware-release.pem -rawin -in SHA256SUMS -sigfile SHA256SUMS.sig
```

It must print `Signature Verified Successfully`. Then compare the file's hash with its line in
`SHA256SUMS`: `sha256sum --check --ignore-missing SHA256SUMS` on Linux, or in PowerShell:

```powershell
$file = "Chudware-<version>-x86_64.msi"
(Get-Content SHA256SUMS) -contains "$((Get-FileHash $file).Hash.ToLower())  $file"
```

It must print `True`. The `.deb` and `.rpm` have the same name in every release, so check that the
list also names the version you expect.

**2. The file was built from the public source.** GitHub keeps a signed statement for each
installer, package and parts list: which commit and which workflow run made it. With the
[GitHub CLI](https://cli.github.com), signed in to any account:

```bash
gh attestation verify Chudware-<version>-x86_64.msi --repo Chudware-Foundation/Chudware --signer-workflow Chudware-Foundation/Chudware/.github/workflows/release.yml --source-ref refs/tags/v<version>
```

It ends with `Verification succeeded!`, and in a script with exit code 0. Add `--format json` to keep the result as a record. Chudware's builds run on the project's own
machines, not GitHub's, so `--deny-self-hosted-runners` fails.

To repeat the check on a machine without internet, run `gh attestation download <file> --repo
Chudware-Foundation/Chudware` and `gh attestation trusted-root > trusted_root.jsonl` on the
connected one, and add `--bundle <downloaded file> --custom-trusted-root trusted_root.jsonl` to the
command above.

**What is in it.** `Chudware-<version>-windows-x86_64.cdx.json` and
`Chudware-<version>-linux-x86_64.cdx.json` are parts lists (SBOM) in CycloneDX 1.6 format, which
vulnerability scanners read. They cover the Python packages, the C++ libraries and the embedded
browser. The helper programs setup downloads are listed too, with their versions and hashes,
marked `installed by setup`. The Copilot runtime is listed without a version, because you choose
it.

If a check fails, do not install the file, and [tell us](#reporting-a-problem).

## 2. Policies

| | Windows: DWORD, unless noted, in `HKLM\Software\Policies\Chudware` | Linux: `/etc/chudware/policy.json` |
|---|---|---|
| No general shell for the Copilot | `DisableAgentShell` = 1 | `{"disable_agent_shell": true}` |
| One approved Copilot runtime version | `CopilotRuntimeVersion` = `19.8.8` (a string, REG_SZ) | `{"copilot_runtime_version": "19.8.8"}` |

```powershell
New-Item "HKLM:\Software\Policies\Chudware" -Force | Out-Null
Set-ItemProperty "HKLM:\Software\Policies\Chudware" DisableAgentShell 1 -Type DWord
Set-ItemProperty "HKLM:\Software\Policies\Chudware" CopilotRuntimeVersion "19.8.8" -Type String
```

Deploy the values with Group Policy Preferences or your management tool. Make sure only
administrators can write the key or file. Users cannot turn a policy off in the app; a policy
that exists but cannot be read counts as on. Restart Chudware after a change.

Neither policy blocks the network. That is the firewall's job, in the next section.

**`DisableAgentShell`** takes away the Copilot's general shell, code cells and file-writing tools.
It keeps Chudware's own CAD and project tools, which can still look things up on the web.

**`CopilotRuntimeVersion`** holds the Copilot's runtime (`omp`) at the version you approved.
Without it, Chudware installs the newest version and updates it in the background. With it:

- A machine without the runtime gets exactly that version. Any other version, older or newer, is
  replaced by it the next time the Copilot starts. Background updates stop.
- `CHUDWARE_OMP_BIN` and an `omp` found elsewhere must be that version too, or the Copilot does
  not start.
- The version is what the program reports about itself, and Chudware checks its download against
  the SHA-256 published by the runtime's own build service. To approve exact bytes, distribute
  the file yourself, make it read-only for users and allow it by hash in AppLocker or App Control.
- Each Chudware release has an oldest runtime it works with. If the approved version is older,
  the Copilot says so and stays off until you approve a newer one. `omp --version` shows the
  version of an installed copy.
- Behind a firewall that blocks the download, put the approved version in place yourself.

## 3. Firewall rules

**Block all outbound traffic by default, and allow only what the machine needs.** Do this for the
machine, or for the users who run Chudware. It is the only setup that covers everything, because
Chudware also starts programs that are not its own: Git, the user's web browser, helper programs
and, unless `DisableAgentShell` is set, anything the Copilot chooses to run.

If you cannot do that, block Chudware's own programs. This leaves the others open:

```powershell
$dir = "C:\Program Files\Chudware"
Get-ChildItem $dir -Recurse -Filter *.exe | ForEach-Object {
    New-NetFirewallRule -DisplayName "Chudware block: $($_.Name)" -Direction Outbound `
        -Action Block -Program $_.FullName | Out-Null
}
```

Run it again after every update. Add rules for `%LOCALAPPDATA%\omp\omp.exe` and the programs under
`%APPDATA%\Chudware\tools` for each user, and for Git. The Microsoft Store version shows web pages
with Microsoft's WebView2 Runtime, a program outside Chudware's folder, so use the MSI.

On Linux, use an nftables or systemd rule for the users or slice that run Chudware.

Block outbound SMB (TCP 445) to other networks at the network edge as well: a file can name a
network path.

Block inbound connections to Chudware too. Phone photo capture opens a port on the local network
while someone uses it, and the photos travel over that network unencrypted. Do not use it for
controlled parts.

Loopback traffic must stay allowed. Chudware's own parts and a local model use it.

**What users see behind the firewall.** Modeling, drawings, simulation, web pages saved earlier
and a local model keep working. Update checks, downloads, cloud AI, vendor and price lookups, web
research, Box, GitHub and remote Git repositories fail with a network error. Chudware does not
know it is meant to stay offline, so it still tries, and your firewall log will show it.

## 4. AI

- A cloud AI provider receives prompts and project details in readable form. For controlled
  data, treat that as a release to the provider and everyone with access there.
- Behind the firewall, AI needs a model on the same computer, for example Ollama.
- **Sensitive data: local AI model only**, a setting each user can change, also allows only a local
  model, in the Copilot and in property panels. Replacing names and
  dimensions in text cannot reliably remove technical data, so Chudware sends no prompts to a
  cloud model in this mode. Without a local model the Copilot refuses the request and says so.
  The rest of Chudware keeps its network access, including the web and vendor lookups the
  Copilot can ask for, so this is not a compliance control: use the firewall for that.
- Plan mode (`/plan`) and side questions (`/btw`) cannot change the design or files, or run other
  programs. Plan mode can run Chudware's own checks and simulations. An ordinary message, without
  the policies above, can run any program the user can, without asking.
- A project's own `.omp` settings, plugins and helper agents and its `.env` file are not used by the
  Copilot. `AGENTS.md` and similar notes, rules and skills in a project are, so text in a received
  project can influence it. The chat names such files the first time. Turn them off for one project
  under Settings > AI > Memory. That is the user's choice for each project folder, not a policy, and
  the Copilot still reads any file it opens for its work.

## 5. Files from outside

Chudware reads many formats with large native libraries. STEP, IGES and BREP files, and geometry
in parts from other computers, are read in a separate process with reduced rights. Other formats,
such as DXF, DWG and meshes, are read with the user's rights. Treat files from outside the way you treat Office
documents: scan them, run Chudware as a standard user, and open files you do not trust on a
separate machine or virtual machine.

**Exports.** Chudware can save and export to any folder the user can write to, including network
drives and folders that a cloud service synchronizes. Use Windows or your file server to limit
where users can write.

## 6. Where data is stored

| What | Windows | Linux |
|---|---|---|
| Documents | where the user saves them | same |
| Settings, chats, autosaves, helper programs | `%APPDATA%\Chudware` | `~/.local/share/Chudware` |
| Copilot runtime sessions and sign-ins | `%USERPROFILE%\.omp` | `~/.omp` |
| Crash dumps (parts of memory) | `%APPDATA%\Chudware\crashes` and `%APPDATA%\Chudware\logs`; `%LOCALAPPDATA%\CrashDumps` if Windows keeps them | system setting |

Chudware does not encrypt documents, chats or crash dumps, all of which can contain design
data. Use full-disk encryption with a validated module, and include these folders in your
retention and disposal rules. `%APPDATA%` can roam to a server; exclude `Chudware` if it does.
Keys in Chudware's settings are protected with Windows DPAPI when Windows offers it, and are plain
text otherwise and on Linux. Provider sign-ins are kept by the Copilot runtime in its own folder.
Treat both folders as holding credentials.

Access control, marking, audit logging and multi-factor sign-in come from the operating system
and your file storage, not from Chudware.

## 7. Checking a deployment

1. **Check now** in the About window fails.
2. A web page does not open in the in-app browser, or in the user's own browser.
3. Asked to run a command in the shell, the Copilot in Agent mode answers that it cannot.
4. Watch the machine with your own network monitor while a user opens a project, exports,
   runs a simulation and uses the Copilot. Only loopback connections should succeed.

## Reporting a problem

Report security problems privately, as [SECURITY.md](../../.github/SECURITY.md) describes.
