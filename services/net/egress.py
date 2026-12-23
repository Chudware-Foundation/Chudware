"""What an administrator decides about the Copilot, and what keeps a model on this computer.

Users cannot undo the administrator's policies:

* Windows: values in ``HKLM\\Software\\Policies\\Chudware``
* Linux: keys in ``/etc/chudware/policy.json``

``DisableAgentShell`` / ``disable_agent_shell`` takes the general shell away from the Copilot
(:func:`agent_shell_allowed`). ``CopilotRuntimeVersion`` / ``copilot_runtime_version``, a string,
holds the Copilot's runtime at one approved version (:func:`copilot_runtime_version`).

Nothing here blocks the network: docs/reference/ENTERPRISE_DEPLOYMENT.md has the firewall rules.
"""
from __future__ import annotations

import ipaddress
import json
import re
import sys

POLICY_KEY = r"Software\Policies\Chudware"
DISABLE_AGENT_SHELL = ("DisableAgentShell", "disable_agent_shell")  # registry value, policy.json key
COPILOT_RUNTIME_VERSION = ("CopilotRuntimeVersion", "copilot_runtime_version")
POLICY_FILE = "/etc/chudware/policy.json"
# Read once: tests of installer code change sys.platform.
_WINDOWS = sys.platform == "win32"

_DEAD_PROXY = "http://127.0.0.1:9"  # nobody listens there
#: Keeps a program that honours proxy settings on this computer.
LOCAL_ONLY_ENV = {
    **dict.fromkeys(("HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY",
                     "http_proxy", "https_proxy", "all_proxy"), _DEAD_PROXY),
    "NO_PROXY": "localhost,127.0.0.1,::1",
    "no_proxy": "localhost,127.0.0.1,::1",
}


def _policy_value(setting: tuple[str, str]) -> object:
    """The administrator's value for *setting*, or None when there is none.

    Raises OSError or ValueError when a policy exists but cannot be read."""
    value, key_name = setting
    if _WINDOWS:
        import winreg

        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, POLICY_KEY, 0,
                                winreg.KEY_READ | winreg.KEY_WOW64_64KEY) as key:
                return winreg.QueryValueEx(key, value)[0]
        except FileNotFoundError:
            return None
    try:
        with open(POLICY_FILE, encoding="utf-8") as stream:
            policy = json.load(stream)
    except FileNotFoundError:
        return None
    if not isinstance(policy, dict):
        raise ValueError(f"{POLICY_FILE} is not a JSON object")
    return policy.get(key_name)


def agent_shell_allowed() -> bool:
    """Whether the Copilot may run programs of its own choosing. A policy that cannot be read
    counts as on."""
    try:
        return not _policy_value(DISABLE_AGENT_SHELL)
    except (OSError, ValueError):
        return False


def copilot_runtime_version() -> str | None:
    """The one Copilot runtime version the administrator approved, or None for no limit.

    Raises ValueError when the policy exists but names no version: that must stop the Copilot,
    not lift the limit."""
    try:
        value = _policy_value(COPILOT_RUNTIME_VERSION)
    except OSError as exc:
        raise ValueError(f"the policy cannot be read ({exc})") from exc
    if value is None:
        return None
    if not isinstance(value, str) or not re.fullmatch(r"\d+\.\d+\.\d+", value.strip()):
        raise ValueError(f"{COPILOT_RUNTIME_VERSION[0]} must be a version such as 19.8.8, not {value!r}")
    return value.strip()


def is_loopback(host: object) -> bool:
    if isinstance(host, (bytes, bytearray)):
        host = bytes(host).decode("ascii", "replace")
    if host is None or host == "":
        return True
    name = str(host).strip("[]").split("%", 1)[0].lower()
    if name in ("localhost", "0.0.0.0"):
        return True
    try:
        address = ipaddress.ip_address(name)
    except ValueError:
        return False
    mapped = getattr(address, "ipv4_mapped", None)
    return (mapped or address).is_loopback
