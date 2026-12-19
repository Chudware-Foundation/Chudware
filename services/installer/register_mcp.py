"""Register Chudware (formerly Billet / AI-CAD) as an MCP server in the machine's Claude install(s).

Adds a "chudware" entry to the `mcpServers` map of (any legacy "ai-cad" entry is left
in place on register — existing tooling references it — and removed on --unregister):
  * Claude Desktop : %APPDATA%/Claude/claude_desktop_config.json (~/.config/Claude on Linux,
                     ~/Library/Application Support/Claude on macOS), plus the Microsoft Store
                     build's own config (%LOCALAPPDATA%/Claude-Data/claude_<id>/ or the
                     package's virtualized %APPDATA%) when that build is installed
  * Claude Code     : ~/.claude.json

Idempotent and non-destructive: backs up each file before writing and only writes when the
entry actually changes. Use --dry-run to preview, --unregister to remove.

    python -m services.installer.register_mcp [--dry-run] [--unregister]
        [--python <exe>] [--mcp-bin <exe>] [--cwd <dir>] [--target desktop|code]
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import sys
from pathlib import Path

from services import paths

SERVER_NAME = "chudware"
SERVER_NAME_LEGACY = "ai-cad"  # left in place on register; removed on --unregister


def default_python() -> Path:
    if sys.platform == "win32":
        return paths.RUNTIME / "venv" / "Scripts" / "python.exe"
    return paths.RUNTIME / "venv" / "bin" / "python"


def default_mcp_bin() -> Path | None:
    value = os.environ.get("CHUDWARE_MCP_BIN")
    return Path(value).expanduser().resolve() if value else None

def adjacent_mcp_bin(cwd: Path) -> Path:
    # A Windows release keeps it in a standalone folder of its own.
    name = Path("sidecars", "chudware-mcp", "chudware-mcp.exe") if os.name == "nt" else "chudware-mcp"
    return (cwd.expanduser().resolve() / name).resolve()


DESKTOP_CONFIG = "claude_desktop_config.json"


def store_desktop_configs(localappdata: Path) -> list[Path]:
    """Config files of Microsoft Store (MSIX) Claude Desktop installs, which never read
    %APPDATA%/Claude. Current builds keep user data in %LOCALAPPDATA%/Claude-Data/claude_<id>;
    older builds use the package's virtualized %APPDATA% unless the app left a
    ``.user-data-left*`` marker there after moving the data to Claude-Data."""
    found = sorted(d / DESKTOP_CONFIG for d in (localappdata / "Claude-Data").glob("claude_*")
                   if d.is_dir())
    for d in sorted((localappdata / "Packages").glob("Claude_*")):
        roaming = d / "LocalCache" / "Roaming" / "Claude"
        if roaming.is_dir() and not any(roaming.glob(".user-data-left*")):
            found.append(roaming / DESKTOP_CONFIG)
    return found


def desktop_config_dir() -> Path:
    """Claude Desktop's per-user config directory on this platform."""
    home = Path.home()
    if appdata := os.environ.get("APPDATA"):
        return Path(appdata) / "Claude"
    if sys.platform == "win32":
        return home / "AppData" / "Roaming" / "Claude"
    if sys.platform == "darwin":
        return home / "Library" / "Application Support" / "Claude"
    return Path(os.environ.get("XDG_CONFIG_HOME") or home / ".config") / "Claude"


def config_paths() -> dict[str, Path]:
    """Config file per target; Store installs add ``desktop:<dir>`` keys (target "desktop")."""
    home = Path.home()
    localappdata = Path(os.environ.get("LOCALAPPDATA", home / "AppData" / "Local"))
    out = {"desktop": desktop_config_dir() / DESKTOP_CONFIG}
    for path in store_desktop_configs(localappdata):
        out[f"desktop:{path.parent.name}"] = path
    out["code"] = home / ".claude.json"
    return out


def server_entry(python_exe: Path, cwd: Path, hostd_bin: Path | None = None,
                 mcp_bin: Path | None = None) -> dict:
    cwd = cwd.expanduser().resolve()
    adjacent = adjacent_mcp_bin(cwd)
    supplied = mcp_bin if mcp_bin is not None else default_mcp_bin()
    if supplied is not None and supplied.expanduser().resolve() != adjacent:
        raise ValueError("CHUDWARE_MCP_BIN/--mcp-bin must name the adjacent packaged MCP binary")
    use_compiled = supplied is not None or adjacent.is_file()
    env: dict[str, str] = {}
    if hostd_bin is not None:
        # Pin the installed engine-host daemon so MCP sessions and the GUI share ONE
        # daemon (same binary path -> same instance key -> same socket/pipe).
        env["CHUDWARE_HOSTD_BIN"] = str(hostd_bin)
    if use_compiled:
        command = str(adjacent)
        command_args = ["--module", "mcp"]
    else:
        # Developer-source registration only. A packaged install carries the adjacent binary
        # and therefore never emits a Python fallback.
        command = str(python_exe)
        command_args = ["-m", "services.mcp.server"]
        # Claude Code starts stdio servers in the user's project folder and Claude Desktop
        # in its own directory; neither honours `cwd`, so `-m services...` needs the path.
        env["PYTHONPATH"] = str(cwd)
    return {
        "command": command,
        "args": command_args,
        "cwd": str(cwd),
        "env": env,
    }


def _load(path: Path) -> dict | None:
    if path.exists():
        try:
            return json.loads(path.read_text(encoding="utf-8"))
        except Exception:  # noqa: BLE001 -- leave unreadable or unparseable configs alone
            return None
    return {}


def apply(python_exe: Path, cwd: Path, targets: list[str], dry_run: bool,
          unregister: bool, hostd_bin: Path | None = None,
          mcp_bin: Path | None = None) -> dict:
    entry = server_entry(python_exe, cwd, hostd_bin, mcp_bin)
    out: dict = {}
    for name, path in config_paths().items():
        if name.split(":", 1)[0] not in targets:
            continue
        cfg = _load(path)
        if cfg is None:
            out[name] = {"path": str(path), "exists": path.exists(),
                         "changed": False, "wrote": False, "reason": "unparseable"}
            continue
        servers = cfg.get("mcpServers") or {}
        if unregister:
            changed = SERVER_NAME in servers or SERVER_NAME_LEGACY in servers
            servers.pop(SERVER_NAME, None)
            servers.pop(SERVER_NAME_LEGACY, None)  # remove legacy id on explicit unregister
        else:
            changed = servers.get(SERVER_NAME) != entry
            servers[SERVER_NAME] = entry
            # Leave any legacy "ai-cad" entry alone — existing tooling references it.
        cfg["mcpServers"] = servers

        wrote = False
        if changed and not dry_run:
            path.parent.mkdir(parents=True, exist_ok=True)
            if path.exists():
                shutil.copy2(path, path.with_suffix(path.suffix + ".chudware-bak"))
            path.write_text(json.dumps(cfg, indent=2), encoding="utf-8")
            wrote = True
        out[name] = {"path": str(path), "exists": path.exists(),
                     "changed": changed, "wrote": wrote}
    return out


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description="Register Chudware MCP server with Claude.")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--unregister", action="store_true")
    ap.add_argument("--python", type=Path, default=default_python())
    ap.add_argument("--mcp-bin", type=Path, default=default_mcp_bin(),
                    help="compiled MCP executable (must be adjacent to --cwd)")
    # Source default is the repository root: it becomes PYTHONPATH, which must hold the
    # `services` package (pointing it at services/ itself shadows the PyPI `mcp` SDK).
    ap.add_argument("--cwd", type=Path, default=Path(__file__).resolve().parents[2])
    ap.add_argument("--target", choices=["desktop", "code", "both"], default="both")
    ap.add_argument("--hostd-bin", type=Path, default=None,
                    help="installed chudware-hostd binary; written into the server env as "
                         "CHUDWARE_HOSTD_BIN so MCP sessions attach to the installed daemon")
    args = ap.parse_args(argv)

    if args.mcp_bin is not None:
        args.mcp_bin = args.mcp_bin.expanduser().resolve()
    try:
        entry = server_entry(args.python, args.cwd, args.hostd_bin, args.mcp_bin)
    except ValueError as exc:
        ap.error(str(exc))
    if not args.unregister and entry["args"] == ["--module", "mcp"] and not Path(
            entry["command"]).is_file():
        ap.error(f"compiled MCP executable not found: {entry['command']}")

    targets = ["desktop", "code"] if args.target == "both" else [args.target]
    res = apply(args.python, args.cwd, targets, args.dry_run, args.unregister,
                hostd_bin=args.hostd_bin, mcp_bin=args.mcp_bin)
    print(json.dumps({
        "action": "unregister" if args.unregister else "register",
        "dry_run": args.dry_run,
        "server": SERVER_NAME,
        "entry": entry,
        "targets": res,
    }, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
