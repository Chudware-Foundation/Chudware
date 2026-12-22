# Self-hosted runner hooks

The job-started hook each self-hosted machine runs before every job
(`ACTIONS_RUNNER_HOOK_JOB_STARTED`). It fails the job in seconds unless it is the owner's own
push, tag or manual run of this repository, so a fork's pull request can never run code on
the owner's machines ([CI.md](../../../docs/reference/CI.md#release-build-machines)).

These files are the reference copies. The deployed copies are owned by root or the
administrators and are not updated from the repository: a workflow must never be able to
change its own gate. **After renaming or moving the repository, or changing the owner's
account, update these files and redeploy them on every machine first**, then run
`runner-check` to confirm each machine accepts jobs again. Until then every job on a stale
machine fails with "this self-hosted runner only runs ...".

| Machine | Installed at | Deploy |
|---|---|---|
| hunter-pc (Linux) | `/usr/local/libexec/chudware-runner-gate.sh` | `sudo install -m 755 -o root -g root chudware-runner-gate.sh /usr/local/libexec/` |
| ThinkPad T14, yakub-pc (Windows) | `C:\Program Files\chudware-runner\gate.ps1` | From an elevated PowerShell: `Copy-Item gate.ps1 'C:\Program Files\chudware-runner\gate.ps1'` |

Each runner points at its hook through `ACTIONS_RUNNER_HOOK_JOB_STARTED` in the runner
directory's `.env` file.
