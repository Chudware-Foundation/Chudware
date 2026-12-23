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
2. Set the `NetworkLockdown` policy.
3. Block Chudware's programs in the firewall. **This is the control that is enforced by the
   operating system; the policy is the layer that makes the app behave well behind it.**
4. If you want the Copilot, run its model on the same computer.
5. Install updates yourself, after your own approval.

## 1. Install without internet use

```powershell
msiexec /i Chudware-<version>-x86_64.msi /qn NOUPDATECHECK=1
[Environment]::SetEnvironmentVariable("CHUDWARE_NO_AUTO_SETUP", "1", "Machine")
```

- `NOUPDATECHECK=1` turns the automatic update check off for the machine. **Check now** in
  the About window still works unless network lockdown is on.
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
| Nothing outside this computer | `NetworkLockdown` = 1 | `{"network_lockdown": true}` |
| No general shell for the Copilot | `DisableAgentShell` = 1 | `{"disable_agent_shell": true}` |
| One approved Copilot runtime version | `CopilotRuntimeVersion` = `19.8.8` (a string, REG_SZ) | `{"copilot_runtime_version": "19.8.8"}` |

```powershell
New-Item "HKLM:\Software\Policies\Chudware" -Force | Out-Null
Set-ItemProperty "HKLM:\Software\Policies\Chudware" NetworkLockdown 1 -Type DWord
Set-ItemProperty "HKLM:\Software\Policies\Chudware" CopilotRuntimeVersion "19.8.8" -Type String
```

Deploy the value with Group Policy Preferences or your management tool. Make sure only
administrators can write the key or file. Users cannot turn a policy off in the app; a policy
that exists but cannot be read counts as on. Restart Chudware after a change.

**`NetworkLockdown`** keeps Chudware on this computer. There is no setting for it in the app. While
it is on:

- AI requests go only to a model on the same computer.
- Update checks, downloads, vendor, pricing and quote lookups, web research, Box, GitHub and
  bug reports are refused. Git works with local repositories only.
- The in-app browser does not start, and phone photo capture does not open a port.
- Copilot loses its general shell, code cells, web search and file-writing tools, and keeps
  Chudware's own CAD and project tools.
- Servers on your own network are refused too, including network printers, machine
  connections and an on-site model or Git server.

**`DisableAgentShell`** does only the Copilot part. Use it where the network is allowed.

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
- With `NetworkLockdown` on, nothing is downloaded: put the approved version in place yourself.

## 3. Firewall rules

Lockdown works inside Chudware. Programs it starts are given settings that keep them offline,
but a program can ignore those, and compiled libraries can open connections the policy does
not see. Block the programs themselves:

```powershell
$dir = "C:\Program Files\Chudware"
Get-ChildItem $dir -Recurse -Filter *.exe | ForEach-Object {
    New-NetFirewallRule -DisplayName "Chudware block: $($_.Name)" -Direction Outbound `
        -Action Block -Program $_.FullName | Out-Null
}
```

Add rules for `%LOCALAPPDATA%\omp\omp.exe` and the programs under `%APPDATA%\Chudware\tools`
for each user, or deny outbound traffic by default. On Linux, use an nftables or systemd rule
for the users or slice that run Chudware. Outbound SMB (TCP 445) to other networks should be
blocked at the network edge as well: a file can name a network path.

Loopback traffic must stay allowed. Chudware's own parts and a local model use it.

## 4. AI

- A cloud AI provider receives prompts and project details in readable form. For controlled
  data, treat that as a release to the provider and everyone with access there.
- With `NetworkLockdown` on, AI needs a model on the same computer, for example Ollama.
- **Sensitive data: local AI model only**, a setting each user can change, also allows only a local
  model, in the Copilot and in property panels. Replacing names and
  dimensions in text cannot reliably remove technical data, so Chudware sends no prompts to a
  cloud model in this mode. Without a local model the Copilot refuses the request and says so.
  The rest of Chudware keeps its network access, including the web and vendor lookups the
  Copilot can ask for, so this is not a compliance control: use `NetworkLockdown` for that.
- Ask and Plan modes cannot change files or run programs. Agent mode, without the policies
  above, can run any program the user can, without asking.
- A project's own `.omp` settings and `.env` file are not used by the Copilot. `AGENTS.md` and
  similar notes in a project still are, so text in a received project can influence it.

## 5. Files from outside

Chudware reads many formats with large native libraries. Most run in the same process as your
open documents, with the user's rights. Treat files from outside the way you treat Office
documents: scan them, run Chudware as a standard user, and open files you do not trust on a
separate machine or virtual machine.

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

1. Settings > AI > Behavior shows **Sensitive data: local AI model only** on, disabled, and "Set by
   your organization."
2. **Check now** in the About window is refused.
3. Watch the machine with your own network monitor while a user opens a project, exports,
   runs a simulation and uses the Copilot. Only loopback connections should appear.

## Reporting a problem

Report security problems privately, as [SECURITY.md](../../.github/SECURITY.md) describes.
