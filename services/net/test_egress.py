"""Network lockdown: what turns it on, and what it refuses once it is."""
from __future__ import annotations

import json
import os
import socket
import subprocess
import sys
from pathlib import Path

import pytest

from services.net import egress

REPO = Path(__file__).resolve().parents[2]


def _run(tmp_path, config, code):
    """Run *code* in a fresh services process whose user config.json is *config*."""
    root = tmp_path / "Chudware"
    root.mkdir(exist_ok=True)
    if config is not None:
        text = config if isinstance(config, str) else json.dumps(config)
        (root / "config.json").write_text(text, encoding="utf-8")
    env = {**os.environ, "APPDATA": str(tmp_path), "XDG_DATA_HOME": str(tmp_path),
           "PYTHONPATH": str(REPO)}
    env.pop("CHUDWARE_CELL", None)
    done = subprocess.run([sys.executable, "-c", code], env=env, cwd=REPO, timeout=60,
                          capture_output=True, encoding="utf-8")
    assert done.returncode == 0, done.stderr
    return done.stdout.split()


CONNECT = """
import socket, services
from services.net import egress
s = socket.socket(); s.settimeout(0.2)
try: s.connect(("192.0.2.1", 80)); print("connected")
except egress.EgressBlocked: print("blocked")
except OSError: print("tried")
"""


@pytest.mark.parametrize("config, expected", [
    (None, "tried"),
    ({}, "tried"),
    ({"compliance_mode": "redact"}, "tried"),
    ({"offline_mode": True}, "blocked"),
    ({"compliance_mode": "local-only"}, "blocked"),
    ({"copilot": {"location": "this_computer_only"}}, "blocked"),
    ('{"offline_mode": tr', "blocked"),  # half written: never read as "offline is off"
])
def test_a_services_process_follows_the_user_setting(tmp_path, config, expected):
    assert _run(tmp_path, config, CONNECT) == [expected]


def test_lockdown_covers_urllib_and_name_lookups_and_children(tmp_path):
    out = _run(tmp_path, {"offline_mode": True}, """
import os, socket, subprocess, sys, urllib.request, services
from services.net import egress
def refused(call):
    try: call()
    except OSError as exc: return "lockdown" in str(exc)
    return False
print(refused(lambda: urllib.request.urlopen("https://example.com", timeout=5)))
print(refused(lambda: socket.getaddrinfo("example.com", 443)))
print(refused(lambda: socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(b"x", ("192.0.2.1", 9))))
print(refused(lambda: subprocess.Popen(["curl", "https://example.com"])))
print(refused(lambda: subprocess.Popen(["node", "/x/playwright/cli.js", "run-driver"])))
child = "import os; print(os.environ['HTTPS_PROXY'] + ' ' + os.environ['GIT_ALLOW_PROTOCOL'])"
print(subprocess.run([sys.executable, "-c", child], capture_output=True, text=True).stdout)
""")
    assert out == ["True"] * 5 + ["http://127.0.0.1:9", "file"]


def test_lockdown_leaves_loopback_alone(tmp_path):
    out = _run(tmp_path, {"offline_mode": True}, """
import socket, services
with socket.create_server(("127.0.0.1", 0)) as server:
    with socket.create_connection(("localhost", server.getsockname()[1]), timeout=10):
        print("connected")
""")
    assert out == ["connected"]


@pytest.fixture
def state(monkeypatch):
    """This process's lockdown state, restored afterwards along with its environment."""
    monkeypatch.setattr(egress, "_checked_at", float("-inf"))
    monkeypatch.setattr(egress, "_RECHECK_S", 0.0)
    monkeypatch.setattr(egress, "_user_locked", lambda: False)
    monkeypatch.setattr(egress, "machine_locked", lambda: False)
    yield monkeypatch
    monkeypatch.setattr(egress, "machine_locked", lambda: False)
    egress.locked()


def test_the_machine_policy_overrides_the_user(state):
    from services.agent import config

    assert not config.local_only_enabled({"offline_mode": False})
    state.setattr(egress, "machine_locked", lambda: True)
    assert config.local_only_enabled({"offline_mode": False})
    assert config.consent_tier({"telemetry_consent": "full"}) == "off"
    with pytest.raises(egress.EgressBlocked):
        socket.getaddrinfo("example.com", 443)


def test_the_child_environment_is_restored_when_lockdown_ends(state):
    state.setenv("HTTPS_PROXY", "http://proxy.example:8080")
    state.delenv("GIT_ALLOW_PROTOCOL", raising=False)
    state.setattr(egress, "machine_locked", lambda: True)
    assert egress.locked() and os.environ["HTTPS_PROXY"] == "http://127.0.0.1:9"
    state.setattr(egress, "machine_locked", lambda: False)
    assert not egress.locked()
    assert os.environ["HTTPS_PROXY"] == "http://proxy.example:8080"
    assert "GIT_ALLOW_PROTOCOL" not in os.environ


def test_a_test_that_plays_another_system_still_reads_this_ones_policy(monkeypatch):
    here = egress.machine_locked()
    monkeypatch.setattr(sys, "platform", "linux" if sys.platform == "win32" else "win32")
    assert egress.machine_locked() == here
    monkeypatch.setattr(egress, "POLICY_FILE", os.devnull)  # an unreadable policy counts as on
    monkeypatch.setattr(egress, "POLICY_KEY", r"Software\ChudwareTest\None")
    assert egress.machine_locked() == (os.name != "nt")


@pytest.mark.skipif(sys.platform == "win32", reason="Windows keeps the policy in the registry")
@pytest.mark.parametrize("text, expected", [
    ('{"network_lockdown": true}', True), ('{"network_lockdown": false}', False),
    ("{}", False), ("[]", True), ("not json", True),
])
def test_policy_file(tmp_path, monkeypatch, text, expected):
    policy = tmp_path / "policy.json"
    monkeypatch.setattr(egress, "POLICY_FILE", str(policy))
    assert not egress.machine_locked()
    policy.write_text(text, encoding="utf-8")
    assert egress.machine_locked() is expected


@pytest.mark.parametrize("host, expected", [
    ("127.0.0.1", True), ("127.8.0.1", True), ("::1", True), ("::ffff:127.0.0.1", True),
    ("localhost", True), (b"localhost", True), (None, True), ("", True),
    ("10.0.0.5", False), ("example.com", False), ("127.0.0.1.example.com", False),
    ("::ffff:8.8.8.8", False),
])
def test_is_loopback(host, expected):
    assert egress.is_loopback(host) is expected


def test_redact_mode_never_reaches_a_cloud_model_online():
    from services.agent.online_turn import resolve_model_and_effort

    cloud = {"provider": "anthropic", "model": "claude-opus-5-6"}
    local = {"provider": "llamacpp", "model": "gemma-4-e4b"}

    def resolve(request, mode):
        return resolve_model_and_effort("make a bracket", request, {"compliance_mode": mode}, None)

    with pytest.raises(ValueError, match="on this computer"):
        resolve(cloud, "redact")
    assert resolve(local, "redact")[1] == "llamacpp"
    assert resolve(cloud, "off")[1] == "anthropic"


def test_an_administrator_can_turn_off_only_the_shell(monkeypatch):
    policy = {egress.DISABLE_AGENT_SHELL}
    monkeypatch.setattr(egress, "_machine_policy", lambda setting: setting in policy)
    monkeypatch.setattr(egress, "locked", egress.machine_locked)
    assert not egress.agent_shell_allowed() and egress.child_env() == {}
    policy.clear()
    assert egress.agent_shell_allowed()
    policy.add(egress.NETWORK_LOCKDOWN)  # a shell could reach the network, so it goes too
    assert not egress.agent_shell_allowed() and egress.child_env()["GIT_ALLOW_PROTOCOL"] == "file"


@pytest.mark.parametrize("provider, variables, expected", [
    ("ollama", {}, True), ("ollama", {"OLLAMA_HOST": "0.0.0.0"}, True),
    ("ollama", {"OLLAMA_HOST": "127.0.0.1:11434"}, True),
    ("ollama", {"OLLAMA_HOST": "10.0.0.5:11434"}, False),
    ("ollama", {"OLLAMA_BASE_URL": "https://models.example"}, False),
    ("openai", {}, False), ("anthropic", {}, False)])
def test_a_local_model_is_judged_by_where_the_runtime_sends_it(monkeypatch, provider, variables, expected):
    from services.agent.role_models import runtime_provider_is_local

    for name in ("OLLAMA_HOST", "OLLAMA_BASE_URL"):
        monkeypatch.delenv(name, raising=False)
    for name, value in variables.items():
        monkeypatch.setenv(name, value)
    # The runtime never sees this address, so it cannot make "openai" local.
    assert runtime_provider_is_local(provider, {"base_url": "http://127.0.0.1:8080"}) is expected


@pytest.mark.parametrize("value, expected", [
    (None, None), ("19.8.8", "19.8.8"), (" 19.8.8 ", "19.8.8"),
    ("latest", ValueError), ("", ValueError), (19, ValueError), (OSError("denied"), ValueError)])
def test_the_approved_copilot_version(monkeypatch, value, expected):
    def policy(setting):
        assert setting == ("CopilotRuntimeVersion", "copilot_runtime_version")
        if isinstance(value, OSError):
            raise value
        return value

    monkeypatch.setattr(egress, "_policy_value", policy)
    if expected is ValueError:
        with pytest.raises(ValueError):
            egress.copilot_runtime_version()
    else:
        assert egress.copilot_runtime_version() == expected


@pytest.mark.skipif(sys.platform != "win32", reason="the registry")
def test_policies_are_read_from_the_registry(monkeypatch):
    import winreg

    key = r"Software\ChudwareTest\Policies-%d" % os.getpid()
    monkeypatch.setattr(egress, "POLICY_KEY", key)
    monkeypatch.setattr(winreg, "HKEY_LOCAL_MACHINE", winreg.HKEY_CURRENT_USER)
    assert egress.copilot_runtime_version() is None and not egress.machine_locked()
    try:
        with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, key, 0,
                                winreg.KEY_WRITE | winreg.KEY_WOW64_64KEY) as handle:
            winreg.SetValueEx(handle, "CopilotRuntimeVersion", 0, winreg.REG_SZ, "19.8.8")
            winreg.SetValueEx(handle, "NetworkLockdown", 0, winreg.REG_DWORD, 1)
        assert egress.copilot_runtime_version() == "19.8.8" and egress.machine_locked()
    finally:
        winreg.DeleteKeyEx(winreg.HKEY_CURRENT_USER, key, winreg.KEY_WOW64_64KEY)
        winreg.DeleteKeyEx(winreg.HKEY_CURRENT_USER, r"Software\ChudwareTest", winreg.KEY_WOW64_64KEY)
