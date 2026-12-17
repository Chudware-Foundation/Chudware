#!/usr/bin/env python3
"""Commit as the GitHub account this machine is signed into with the GitHub CLI.

Every commit in this repository is authored, committed and SSH-signed by the person who
made it, under their own GitHub identity. Nobody sets user.name/user.email by hand, passes
--author, exports GIT_AUTHOR_*/GIT_COMMITTER_*, or rewrites authorship with .mailmap.
GitHub refuses unsigned pushes to master, and CI (.github/workflows/commit-identity.yml)
fails any commit whose author is not the account that signed it.

  python scripts/git_identity.py setup        once per clone, and after `gh auth switch`
  python scripts/git_identity.py check        used by scripts/hooks/pre-commit
  python scripts/git_identity.py check-msg F  used by scripts/hooks/commit-msg
  python scripts/git_identity.py check-push   used by scripts/hooks/pre-push (reads stdin)

`setup` reads the active `gh` account, sets this clone's user.name to the GitHub login and
user.email to the account's noreply address, creates a per-account SSH signing key, uploads
it to the account as a signing key (asking gh for the admin:ssh_signing_key scope once),
turns on commit and tag signing, and points core.hooksPath at scripts/hooks.
"""

from __future__ import annotations

import json
import os
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SETUP_HINT = "run: python scripts/git_identity.py setup"

# Identities and trailers that mean an agent or tool, not a person, is credited.
AI_EMAIL = re.compile(r"@(anthropic\.com|openai\.com)\b|noreply@(claude|cursor)\b", re.I)
AI_NAME = re.compile(r"^(opus|sonnet|haiku|fable|claude|codex|gpt|copilot|cursor)([-_ ].*)?$", re.I)
AI_TRAILER = re.compile(
    r"^\s*(co-authored-by:.*\b(claude|anthropic|openai|chatgpt|copilot|cursor|codex)\b"
    r"|.*generated with \[?claude|.*🤖)",
    re.I | re.M,
)


def run(*args: str, check: bool = True, input: str | None = None) -> str:
    proc = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, input=input,
                          encoding="utf-8", errors="replace")
    if check and proc.returncode != 0:
        raise SystemExit(f"git_identity: `{' '.join(args)}` failed:\n{proc.stderr.strip()}")
    return proc.stdout.strip()


def git_config(key: str) -> str:
    return run("git", "config", "--get", key, check=False)


def fail(msg: str) -> None:
    sys.stderr.write(f"\ncommit identity: {msg}\n\n")
    raise SystemExit(1)


def noreply(gh_id: str, login: str) -> str:
    return f"{gh_id}+{login}@users.noreply.github.com"


def active_gh_login() -> str:
    if not shutil.which("gh"):
        fail("the GitHub CLI (gh) is not installed. Install it, `gh auth login`, then " + SETUP_HINT)
    login = run("gh", "config", "get", "-h", "github.com", "user", check=False)
    if not login:
        fail("gh is not signed in to github.com. Run `gh auth login`, then " + SETUP_HINT)
    return login


def split_ident(ident: str) -> tuple[str, str]:
    """`Name <email> 1700000000 +0000` -> (name, email)."""
    m = re.match(r"^(.*?) <([^>]*)>", ident)
    return (m.group(1), m.group(2)) if m else (ident, "")


def identity_problems(name: str, email: str, login: str, gh_id: str, role: str) -> list[str]:
    want = noreply(gh_id, login)
    out = []
    if AI_EMAIL.search(email) or AI_NAME.match(name):
        out.append(f"{role} `{name} <{email}>` credits an AI agent, not a person")
    if email.lower() != want.lower():
        out.append(f"{role} email is `{email}`, expected `{want}` for gh account {login}")
    if name != login:
        out.append(f"{role} name is `{name}`, expected the GitHub login `{login}`")
    return out


def expected_account() -> tuple[str, str]:
    login, gh_id = git_config("chudware.github-login"), git_config("chudware.github-id")
    if not login or not gh_id:
        fail("this clone has no commit identity set up yet; " + SETUP_HINT)
    active = active_gh_login()
    if active != login:
        fail(f"gh's active account is {active}, but this clone commits as {login}. "
             f"Either `gh auth switch -u {login}`, or (if {active} is who is working here) " + SETUP_HINT)
    return login, gh_id


def cmd_check() -> None:
    login, gh_id = expected_account()
    problems = []
    for var, role in (("GIT_AUTHOR_IDENT", "author"), ("GIT_COMMITTER_IDENT", "committer")):
        name, email = split_ident(run("git", "var", var))
        problems += identity_problems(name, email, login, gh_id, role)
    if git_config("commit.gpgsign").lower() != "true" or git_config("gpg.format") != "ssh":
        problems.append("commit signing is off")
    key = git_config("user.signingkey")
    if not key or not Path(os.path.expanduser(key)).exists():
        problems.append(f"signing key `{key}` is missing")
    if problems:
        fail("refusing to commit:\n  - " + "\n  - ".join(problems) +
             "\nCommit as yourself: no --author, no GIT_AUTHOR_*/GIT_COMMITTER_* overrides; " + SETUP_HINT)


def cmd_check_msg(path: str) -> None:
    text = Path(path).read_text(encoding="utf-8", errors="replace")
    body = "\n".join(l for l in text.splitlines() if not l.startswith("#"))
    m = AI_TRAILER.search(body)
    if m:
        fail(f"commit message credits an AI tool (`{m.group(0).strip()}`). "
             "Commits are credited to the person who made them; drop the line.")


def cmd_check_push() -> None:
    login, gh_id = expected_account()
    want = noreply(gh_id, login).lower()
    problems = []
    for line in sys.stdin.read().splitlines():
        parts = line.split()
        if len(parts) != 4 or set(parts[1]) == {"0"}:
            continue  # branch deletion
        revs = run("git", "rev-list", parts[1], "--not", "--remotes", check=False)
        for sha in revs.split():
            fmt = run("git", "log", "-1", "--format=%an%x00%ae%x00%cn%x00%ce%x00%G?", sha)
            an, ae, cn, ce, sig = fmt.split("\x00")
            short = sha[:10]
            if ce.lower() != want or cn != login:
                problems.append(f"{short} was committed by `{cn} <{ce}>`, not {login}")
            if (ae.lower(), an) != (ce.lower(), cn):
                problems.append(f"{short} has author `{an} <{ae}>` different from its committer")
            if sig == "N":
                problems.append(f"{short} is not signed")
    if problems:
        fail("refusing to push commits that are not yours or not signed:\n  - " +
             "\n  - ".join(problems) +
             "\nRe-create them as yourself (" + SETUP_HINT + ", then e.g. "
             "`git rebase --exec 'git commit --amend --no-edit --reset-author' <base>`).")


def gh_json(path: str) -> object:
    return json.loads(run("gh", "api", path))


def ci_commit_problems(repo: str, sha: str, users: dict[str, dict]) -> list[str]:
    """What is wrong with one commit, judged from GitHub's view of it (CI only)."""
    c = gh_json(f"repos/{repo}/commits/{sha}")
    meta, short = c["commit"], sha[:10]
    author, committer = c.get("author") or {}, c.get("committer") or {}
    an, ae = meta["author"]["name"], meta["author"]["email"]
    cn, ce = meta["committer"]["name"], meta["committer"]["email"]
    out = []

    def names_for(login: str) -> set[str]:
        if login not in users:
            users[login] = gh_json(f"users/{login}")
        return {login, users[login].get("name") or login}

    for name, email, role in ((an, ae, "author"), (cn, ce, "committer")):
        if AI_EMAIL.search(email) or AI_NAME.match(name):
            out.append(f"{short}: {role} `{name} <{email}>` credits an AI agent, not a person")
    m = AI_TRAILER.search(meta["message"])
    if m:
        out.append(f"{short}: message credits an AI tool (`{m.group(0).strip()}`)")
    if not meta["verification"]["verified"]:
        out.append(f"{short}: signature not verified by GitHub ({meta['verification']['reason']})")
    if not author.get("login"):
        out.append(f"{short}: author email `{ae}` is not a verified email of any GitHub account")
    elif an not in names_for(author["login"]):
        out.append(f"{short}: author name `{an}` is not account {author['login']}'s login or name")
    if committer.get("login") == "web-flow":
        return out  # made and signed by GitHub itself (PR merge, web edit)
    if not committer.get("login"):
        out.append(f"{short}: committer email `{ce}` is not a verified email of any GitHub account")
    elif author.get("login") and author["login"] != committer["login"]:
        out.append(f"{short}: authored as {author['login']} but committed by {committer['login']}")
    elif cn not in names_for(committer["login"]):
        out.append(f"{short}: committer name `{cn}` is not account {committer['login']}'s login or name")
    return out


def cmd_ci() -> None:
    repo, event = os.environ["GITHUB_REPOSITORY"], os.environ["GITHUB_EVENT_NAME"]
    payload = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text(encoding="utf-8"))
    if event == "pull_request":
        n = payload["pull_request"]["number"]
        pages = json.loads(run("gh", "api", "--paginate", "--slurp",
                               f"repos/{repo}/pulls/{n}/commits"))
        shas = [c["sha"] for page in pages for c in page]
    else:  # push to master: force-pushes are blocked, so `before` is an ancestor
        shas = run("git", "rev-list", f"{payload['before']}..{payload['after']}").split()
    users: dict[str, dict] = {}
    problems = [p for sha in shas for p in ci_commit_problems(repo, sha, users)]
    print(f"checked {len(shas)} commit(s)")
    if problems:
        print("::error::commits must be authored, committed and signed by their own GitHub "
              "account (python scripts/git_identity.py setup)")
        print("\n".join(problems))
        raise SystemExit(1)


def ensure_signing_scope() -> None:
    proc = subprocess.run(["gh", "auth", "status", "-h", "github.com", "--active"], cwd=ROOT,
                          capture_output=True, text=True)
    if "admin:ssh_signing_key" in proc.stdout + proc.stderr:
        return
    print("gh needs the admin:ssh_signing_key scope to register your signing key.\n"
          "Approve it in the browser window gh opens (one time per machine).", flush=True)
    if subprocess.run(["gh", "auth", "refresh", "-h", "github.com", "-s", "admin:ssh_signing_key"],
                      cwd=ROOT).returncode != 0:
        fail("gh auth refresh did not complete; rerun setup once it can.")


def cmd_setup() -> None:
    login = active_gh_login()
    user = json.loads(run("gh", "api", "user"))
    if user["login"] != login:
        fail(f"gh config says {login} but the API token belongs to {user['login']}; fix `gh auth`.")
    gh_id = str(user["id"])
    email = noreply(gh_id, login)

    keyfile = Path.home() / ".ssh" / f"git_signing_{login}_ed25519"
    pub = keyfile.with_name(keyfile.name + ".pub")
    if not keyfile.exists():
        keyfile.parent.mkdir(mode=0o700, exist_ok=True)
        run("ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", f"{login} git signing",
            "-f", str(keyfile))
    key_body = " ".join(pub.read_text().split()[:2])

    ensure_signing_scope()
    registered = json.loads(run("gh", "api", "user/ssh_signing_keys", "--paginate"))
    if not any(" ".join(k["key"].split()[:2]) == key_body for k in registered):
        host = platform.node() or "machine"
        run("gh", "ssh-key", "add", str(pub), "--type", "signing", "--title", f"git signing ({host})")

    # Linked worktrees have a .git file and share the clone's local configuration.
    allowed = ROOT / run("git", "rev-parse", "--git-common-dir") / "allowed_signers"
    allowed.write_text(f"{email} {key_body}\n", encoding="utf-8")

    for key, value in (
        ("user.name", login), ("user.email", email),
        ("gpg.format", "ssh"), ("user.signingkey", pub.as_posix()),
        ("gpg.ssh.allowedSignersFile", allowed.as_posix()),
        ("commit.gpgsign", "true"), ("tag.gpgsign", "true"),
        ("core.hooksPath", "scripts/hooks"),
        ("chudware.github-login", login), ("chudware.github-id", gh_id),
    ):
        run("git", "config", "--local", key, value)
    # A global or per-clone override would silently win over the GitHub identity; drop them.
    for var in ("GIT_AUTHOR_NAME", "GIT_AUTHOR_EMAIL", "GIT_COMMITTER_NAME", "GIT_COMMITTER_EMAIL"):
        if os.environ.get(var):
            print(f"warning: {var} is set in your environment; unset it, the hooks will refuse it.")
    print(f"This clone now commits as {login} <{email}>, signed with {pub}.")


def main() -> None:
    args = sys.argv[1:]
    if args[:1] == ["setup"]:
        cmd_setup()
    elif args[:1] == ["check"]:
        cmd_check()
    elif args[:1] == ["check-msg"] and len(args) == 2:
        cmd_check_msg(args[1])
    elif args[:1] == ["check-push"]:
        cmd_check_push()
    elif args[:1] == ["ci"]:
        cmd_ci()
    else:
        print(__doc__)
        raise SystemExit(2)


if __name__ == "__main__":
    main()
