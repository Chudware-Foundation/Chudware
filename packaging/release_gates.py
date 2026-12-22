#!/usr/bin/env python3
"""Hold a release's publish job until the checkpoint gates agree on its commit.

A release is tagged as soon as fast-gate is green, and linux-gate and windows-gate
are started on the same commit at the same moment (docs/reference/RELEASING.md).
The publish job runs this before it publishes anything. For each gate it looks up
the workflow runs on the tagged commit:

  * a run that succeeded           -> that gate passes;
  * otherwise, a run still going   -> wait for it;
  * otherwise, only finished runs  -> fail (failed, cancelled or timed out);
  * no run at all                  -> pass with a warning: nobody started the gate.

Re-running a gate and then the publish job ("Re-run failed jobs") is the way past
a failure that turns out to be unrelated to the release.
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import time
import urllib.request

GATES = ("linux-gate.yml", "windows-gate.yml")


def verdict(runs: list[dict]) -> str:
    """'pass', 'wait', 'fail' or 'none' for one gate's runs on one commit."""
    if any(run.get("status") == "completed" and run.get("conclusion") == "success" for run in runs):
        return "pass"
    if any(run.get("status") != "completed" for run in runs):
        return "wait"
    return "fail" if runs else "none"


def _runs(api: str, repo: str, workflow: str, sha: str, token: str) -> list[dict]:
    url = f"{api}/repos/{repo}/actions/workflows/{workflow}/runs?head_sha={sha}&per_page=100"
    request = urllib.request.Request(url, headers={
        "Accept": "application/vnd.github+json",
        "Authorization": f"Bearer {token}",
        "X-GitHub-Api-Version": "2022-11-28",
    })
    with urllib.request.urlopen(request, timeout=60) as response:
        return json.load(response).get("workflow_runs", [])


def _describe(runs: list[dict]) -> str:
    return ", ".join(f"{run.get('conclusion') or run.get('status')} {run.get('html_url', '')}".strip()
                     for run in runs) or "no run"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", ""))
    parser.add_argument("--sha", required=True)
    parser.add_argument("--timeout-minutes", type=float, default=120)
    parser.add_argument("--poll-seconds", type=float, default=60)
    args = parser.parse_args(argv)
    api = os.environ.get("GITHUB_API_URL", "https://api.github.com")
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN", "")
    deadline = time.monotonic() + args.timeout_minutes * 60

    while True:
        results = {gate: _runs(api, args.repo, gate, args.sha, token) for gate in GATES}
        verdicts = {gate: verdict(runs) for gate, runs in results.items()}
        waiting = [gate for gate, v in verdicts.items() if v == "wait"]
        if not waiting:
            break
        if time.monotonic() >= deadline:
            for gate in waiting:
                print(f"::error::{gate} is still running on {args.sha} after "
                      f"{args.timeout_minutes:g} minutes: {_describe(results[gate])}")
            return 1
        print(f"waiting for {', '.join(waiting)} on {args.sha}", flush=True)
        time.sleep(args.poll_seconds)

    failed = False
    for gate, v in verdicts.items():
        runs = results[gate]
        if v == "pass":
            print(f"{gate} passed on {args.sha}: {_describe([r for r in runs if r.get('conclusion') == 'success'][:1])}")
        elif v == "none":
            print(f"::warning::{gate} was not run on {args.sha}; publishing on the release jobs' own tests")
        else:
            failed = True
            print(f"::error::{gate} did not pass on {args.sha}: {_describe(runs)}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
