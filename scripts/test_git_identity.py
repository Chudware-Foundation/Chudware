"""Exercise signing setup without an account, a key pair or a network connection."""

import json
from pathlib import Path

import pytest

from scripts import git_identity


@pytest.mark.parametrize("linked", [False, True])
def test_setup_keeps_allowed_signers_in_common_git_dir(tmp_path, monkeypatch, linked):
    for name in ("GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_INDEX_FILE"):
        monkeypatch.delenv(name, raising=False)
    monkeypatch.setattr(git_identity, "ROOT", tmp_path)
    monkeypatch.setattr(Path, "home", lambda: tmp_path)
    git_identity.run("git", "init", "--quiet")
    if linked:
        git_identity.run("git", "worktree", "add", "--orphan", "-b", "topic", "checkout")
        monkeypatch.setattr(git_identity, "ROOT", tmp_path / "checkout")

    pub = tmp_path / ".ssh" / "git_signing_example_ed25519.pub"
    pub.parent.mkdir()
    pub.with_suffix("").touch()
    pub.write_text("ssh-ed25519 placeholder comment", encoding="utf-8")
    monkeypatch.setattr(git_identity, "active_gh_login", lambda: "example")
    monkeypatch.setattr(git_identity, "ensure_signing_scope", lambda: None)
    run = git_identity.run

    def offline(*args):
        if args == ("gh", "api", "user"):
            return json.dumps({"login": "example", "id": 42})
        if args == ("gh", "api", "user/ssh_signing_keys", "--paginate"):
            return json.dumps([{"key": "ssh-ed25519 placeholder"}])
        assert args[0] == "git"
        return run(*args)

    monkeypatch.setattr(git_identity, "run", offline)
    git_identity.cmd_setup()

    allowed = tmp_path / ".git" / "allowed_signers"
    assert allowed.read_text(encoding="utf-8") == "42+example@users.noreply.github.com ssh-ed25519 placeholder\n"
    assert Path(run("git", "config", "--local", "gpg.ssh.allowedSignersFile")) == allowed
