# Chudware runner gate (ACTIONS_RUNNER_HOOK_JOB_STARTED). Runs on this machine before every
# job and fails it unless it is the owner's own push, tag or manual run of Chudware-Foundation/Chudware.
# The repository is public, so this keeps fork pull requests from running code here. The
# values come from GitHub's job message; workflow files cannot override GITHUB_* variables.
function Reject([string]$why) {
    Write-Output "::error::this self-hosted runner only runs Hunter-124's own pushes to Chudware-Foundation/Chudware ($why)"
    exit 1
}
if ($env:GITHUB_REPOSITORY -ne 'Chudware-Foundation/Chudware') { Reject "repository $env:GITHUB_REPOSITORY" }
if (@('push', 'workflow_dispatch') -notcontains $env:GITHUB_EVENT_NAME) { Reject "event $env:GITHUB_EVENT_NAME" }
if (-not ($env:GITHUB_REF -ceq 'refs/heads/master' -or $env:GITHUB_REF -clike 'refs/tags/v*')) { Reject "ref $env:GITHUB_REF" }
if ($env:GITHUB_ACTOR -ne 'Hunter-124') { Reject "actor $env:GITHUB_ACTOR" }
if ($env:GITHUB_TRIGGERING_ACTOR -and $env:GITHUB_TRIGGERING_ACTOR -ne 'Hunter-124') { Reject "triggered by $env:GITHUB_TRIGGERING_ACTOR" }
exit 0
