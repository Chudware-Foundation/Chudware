"""Network lockdown: while it is on, this process talks to this computer only.

Two things turn it on. The user's Offline setting does (``offline_mode``,
``compliance_mode: local_only`` or ``copilot.location: this_computer_only`` in config.json).
So does an administrator, for every user of the machine and with no way for them to undo it:

* Windows: DWORD ``NetworkLockdown`` = 1 in ``HKLM\\Software\\Policies\\Chudware``
* Linux: ``{"network_lockdown": true}`` in ``/etc/chudware/policy.json``

``DisableAgentShell`` / ``disable_agent_shell`` in the same places takes only the general
shell away from the Copilot (:func:`agent_shell_allowed`); lockdown implies it.
``CopilotRuntimeVersion`` / ``copilot_runtime_version``, a string, holds the Copilot's runtime
at one approved version (:func:`copilot_runtime_version`).

``services/__init__`` installs an audit hook in every services process. Under lockdown it
refuses name lookups, connections and datagrams to anything but loopback, and refuses to
start browsers and network command-line tools. Other child programs inherit a proxy address
nobody listens on and a git that accepts local repositories only. A program that ignores
those settings, and native code in this process that opens its own sockets, are outside its
reach: docs/reference/ENTERPRISE_DEPLOYMENT.md has the firewall rules that cover them.

core/agent/egress.cpp is the native twin: change the sources of the setting in both.
"""
from __future__ import annotations

import errno
import ipaddress
import json
import os
import re
import sys
import threading
import time
from pathlib import Path

POLICY_KEY = r"Software\Policies\Chudware"
NETWORK_LOCKDOWN = ("NetworkLockdown", "network_lockdown")  # registry value, policy.json key
DISABLE_AGENT_SHELL = ("DisableAgentShell", "disable_agent_shell")
COPILOT_RUNTIME_VERSION = ("CopilotRuntimeVersion", "copilot_runtime_version")
POLICY_FILE = "/etc/chudware/policy.json"
_RECHECK_S = 2.0
# Read once: tests of installer code change sys.platform while the audit hook is on.
_WINDOWS = sys.platform == "win32"

_DEAD_PROXY = ("127.0.0.1", 9)
#: Keeps a program that honours proxy settings on this computer.
LOCAL_ONLY_ENV = {
    **{name: "http://%s:%d" % _DEAD_PROXY for name in (
        "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "http_proxy", "https_proxy", "all_proxy")},
    "NO_PROXY": "localhost,127.0.0.1,::1",
    "no_proxy": "localhost,127.0.0.1,::1",
}
_CHILD_ENV = {**LOCAL_ONLY_ENV, "GIT_ALLOW_PROTOCOL": "file"}
_NETWORK_PROGRAMS = frozenset({
    "chrome", "google-chrome", "google-chrome-stable", "chromium", "chromium-browser",
    "msedge", "microsoft-edge", "firefox", "camoufox",
    "curl", "wget", "ssh", "scp", "sftp", "rsync", "gh",
})
_NETWORK_MARKERS = ("playwright", "patchright", "--cef-daemon")
#: The app shows the same words (host/src/ui/web_panel.cpp).
BROWSER_OFF = "Offline mode is on, so the in-app browser is off."

_lock = threading.RLock()
_installed = False
_checked_at = float("-inf")
_locked = False
_user_state: tuple[object, bool] | None = None  # (config file identity, its answer)
_saved_env: dict[str, str | None] | None = None


class EgressBlocked(PermissionError):
    """Network lockdown refused a connection. An OSError, so callers see a network failure."""

    def __init__(self, target: str):
        super().__init__(errno.EACCES, f"network lockdown is on; {target} was not contacted")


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


def _machine_policy(setting: tuple[str, str]) -> bool:
    """Whether the administrator turned *setting* on. A policy that cannot be read counts as on."""
    try:
        return bool(_policy_value(setting))
    except (OSError, ValueError):
        return True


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


def machine_locked() -> bool:
    return _machine_policy(NETWORK_LOCKDOWN)


def agent_shell_allowed() -> bool:
    """Whether the Copilot may run programs of its own choosing. A shell can reach the network
    in ways no setting of ours covers, so lockdown takes it away too."""
    return not locked() and not _machine_policy(DISABLE_AGENT_SHELL)


def config_locked(cfg: object) -> bool:
    """Whether a config.json document asks for this computer only."""
    if not isinstance(cfg, dict):
        return False
    mode = str(cfg.get("compliance_mode") or "").strip().lower().replace("-", "_")
    copilot = cfg.get("copilot")
    return (bool(cfg.get("offline_mode")) or mode in ("local_only", "localonly", "local")
            or (isinstance(copilot, dict) and copilot.get("location") == "this_computer_only"))


def _config_path() -> Path:
    # This runs while the services package is being imported. Importing services.paths then
    # would start its one-time data migration, so it is asked only once something else has
    # loaded it.
    paths = sys.modules.get("services.paths")
    if paths is not None and hasattr(paths, "_base_dir"):
        return paths.CONFIG
    base = os.environ.get("APPDATA")
    if not base:
        base = (os.path.expanduser(r"~\AppData\Roaming") if os.name == "nt" else
                os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share"))
    return Path(base) / "Chudware" / "config.json"


def _user_locked() -> bool:
    global _user_state
    if os.environ.get("CHUDWARE_CELL"):
        return False  # a hosted cell has its own egress broker and no config.json of a user
    try:
        path = _config_path()
        info = path.stat()
        identity = (str(path), info.st_mtime_ns, info.st_size)
    except FileNotFoundError:
        return False
    except OSError:
        identity = None
    if _user_state is not None and identity is not None and _user_state[0] == identity:
        return _user_state[1]
    try:
        answer = config_locked(json.loads(path.read_text(encoding="utf-8")))
    except (OSError, ValueError):
        # Another process may be writing it. Never read that as "offline is off".
        return _user_state[1] if _user_state is not None else True
    _user_state = (identity, answer)
    return answer


def locked() -> bool:
    """Whether network lockdown is on, rechecked at most every two seconds."""
    global _checked_at, _locked
    with _lock:
        if time.monotonic() - _checked_at >= _RECHECK_S:
            _locked = machine_locked() or _user_locked()
            _checked_at = time.monotonic()
            _apply_child_env(_locked)
        return _locked


def child_env() -> dict[str, str]:
    """What a child started with a hand-built environment needs while lockdown is on."""
    return dict(_CHILD_ENV) if locked() else {}


def _apply_child_env(on: bool) -> None:
    global _saved_env
    if on and _saved_env is None:
        _saved_env = {name: os.environ.get(name) for name in _CHILD_ENV}
        os.environ.update(_CHILD_ENV)
    elif not on and _saved_env is not None:
        # Windows names are case-insensitive: clear every spelling before restoring any.
        for name in _saved_env:
            os.environ.pop(name, None)
        os.environ.update({k: v for k, v in _saved_env.items() if v is not None})
        _saved_env = None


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


def require(action: str) -> None:
    """Raise :class:`EgressBlocked` when *action* needs a network that is locked down."""
    if locked():
        raise EgressBlocked(action)


def _program(value: object) -> str:
    name = os.path.basename(os.fsdecode(value).replace("\\", "/")).lower()
    return name.removesuffix(".exe").removesuffix(".cmd")


def _check_child(executable: object, args: object) -> None:
    if isinstance(args, (str, bytes)):
        argv = os.fsdecode(args).split()
    else:
        argv = [os.fsdecode(a) for a in args or ()]
    names = {_program(value.strip('"')) for value in argv[:1]}
    if executable:
        names.add(_program(executable))
    launch = " ".join([*argv[:3], os.fsdecode(executable) if executable else ""]).lower()
    if names & _NETWORK_PROGRAMS or any(marker in launch for marker in _NETWORK_MARKERS):
        raise EgressBlocked(sorted(names)[0] if names else "a network program")


def _hook(event: str, args: tuple) -> None:
    if event == "subprocess.Popen":
        if locked():
            _check_child(args[0], args[1])
        return
    if not event.startswith("socket."):
        return
    if event in ("socket.connect", "socket.sendto", "socket.sendmsg"):
        address = args[1]
        # A path (Unix socket) or a connected datagram socket (None) names no remote host.
        if not isinstance(address, tuple) or not address:
            return
        if address[:2] == _DEAD_PROXY and locked():  # say why, not "connection refused"
            raise EgressBlocked("the requested server")
        if not is_loopback(address[0]) and locked():
            raise EgressBlocked(str(address[0]))
    elif event in ("socket.getaddrinfo", "socket.gethostbyname", "socket.gethostbyaddr"):
        if not is_loopback(args[0]) and locked():
            raise EgressBlocked(str(args[0]))


def install() -> None:
    """Add the audit hook to this process, once, and prepare the environment of its children."""
    global _installed
    with _lock:
        if _installed:
            return
        _installed = True
        sys.addaudithook(_hook)
        locked()
