#!/bin/bash
# Chudware runner gate (ACTIONS_RUNNER_HOOK_JOB_STARTED). Runs on this machine before every
# job and fails it unless it is the owner's own push, tag or manual run of Chudware-Foundation/Chudware.
# The repository is public, so this keeps fork pull requests from running code here. The
# values come from GitHub's job message; workflow files cannot override GITHUB_* variables.
reject() { echo "::error::this self-hosted runner only runs Hunter-124's own pushes to Chudware-Foundation/Chudware ($1)"; exit 1; }
[ "${GITHUB_REPOSITORY:-}" = "Chudware-Foundation/Chudware" ] || reject "repository ${GITHUB_REPOSITORY:-?}"
case "${GITHUB_EVENT_NAME:-}" in push|workflow_dispatch) ;; *) reject "event ${GITHUB_EVENT_NAME:-?}" ;; esac
case "${GITHUB_REF:-}" in refs/heads/master|refs/tags/v*) ;; *) reject "ref ${GITHUB_REF:-?}" ;; esac
[ "${GITHUB_ACTOR:-}" = "Hunter-124" ] || reject "actor ${GITHUB_ACTOR:-?}"
[ "${GITHUB_TRIGGERING_ACTOR:-Hunter-124}" = "Hunter-124" ] || reject "triggered by ${GITHUB_TRIGGERING_ACTOR}"
exit 0
