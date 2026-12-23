"""The administrator's Copilot policies, and what counts as this computer."""
from __future__ import annotations

import os
import sys

import pytest

from services.net import egress


def test_a_test_that_plays_another_system_still_reads_this_ones_policy(monkeypatch):
    here = egress.agent_shell_allowed()
    monkeypatch.setattr(sys, "platform", "linux" if sys.platform == "win32" else "win32")
    assert egress.agent_shell_allowed() == here
    monkeypatch.setattr(egress, "POLICY_FILE", os.devnull)  # an unreadable policy counts as on
    monkeypatch.setattr(egress, "POLICY_KEY", r"Software\ChudwareTest\None")
    assert egress.agent_shell_allowed() == (os.name == "nt")


@pytest.mark.skipif(sys.platform == "win32", reason="Windows keeps the policy in the registry")
@pytest.mark.parametrize("text, allowed", [
    ('{"disable_agent_shell": true}', False), ('{"disable_agent_shell": false}', True),
    ("{}", True), ("[]", False), ("not json", False),
])
def test_policy_file(tmp_path, monkeypatch, text, allowed):
    policy = tmp_path / "policy.json"
    monkeypatch.setattr(egress, "POLICY_FILE", str(policy))
    assert egress.agent_shell_allowed()
    policy.write_text(text, encoding="utf-8")
    assert egress.agent_shell_allowed() is allowed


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
    assert egress.copilot_runtime_version() is None and egress.agent_shell_allowed()
    try:
        with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, key, 0,
                                winreg.KEY_WRITE | winreg.KEY_WOW64_64KEY) as handle:
            winreg.SetValueEx(handle, "CopilotRuntimeVersion", 0, winreg.REG_SZ, "19.8.8")
            winreg.SetValueEx(handle, "DisableAgentShell", 0, winreg.REG_DWORD, 1)
        assert egress.copilot_runtime_version() == "19.8.8" and not egress.agent_shell_allowed()
    finally:
        winreg.DeleteKeyEx(winreg.HKEY_CURRENT_USER, key, winreg.KEY_WOW64_64KEY)
        winreg.DeleteKeyEx(winreg.HKEY_CURRENT_USER, r"Software\ChudwareTest", winreg.KEY_WOW64_64KEY)
