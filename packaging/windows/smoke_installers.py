"""Compile the Inno Setup and WiX installers around a stub payload.

    python packaging/windows/smoke_installers.py --out DIR

Windows only; reads ISCC and WIX like services.installer.build_release and build_msi. It
catches an authoring mistake in minutes instead of hours into a tagged release. The stub
is unsigned and the results are never published.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import winreg
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO))
from services.installer.build_msi import wix_command, write_payload_authoring  # noqa: E402
from services.installer.build_release import ISS_SCRIPT  # noqa: E402

VERSION = "0.0.1"
EXECUTABLES = ("chudware.exe", "sidecars/chudware-worker/chudware-worker.exe",
               "sidecars/chudware-mcp/chudware-mcp.exe", "chudware-uninstall-helper.exe")
OTHERS = ("payload-manifest.v1.json", "payload-manifest.v1.sig", "install.ps1")
UNINSTALL_KEY = (r"Software\Microsoft\Windows\CurrentVersion\Uninstall"
                 r"\{6B9E2E6B-6B7B-4B7B-9B7B-AICADSETUP01}_is1")


def registry(key: str, name: str = "") -> str:
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key) as handle:
        return winreg.QueryValueEx(handle, name)[0]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    out = parser.parse_args().out.resolve()
    payload = out / "payload"
    payload.mkdir(parents=True)
    for name in EXECUTABLES:
        (payload / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(Path(os.environ["SystemRoot"]) / "System32" / "where.exe", payload / name)
    for name in OTHERS:
        (payload / name).write_text("stub\n", encoding="utf-8")

    subprocess.run([os.environ["ISCC"], str(ISS_SCRIPT), f"/DPayloadDir={payload}",
                    f"/DAppVersion={VERSION}", f"/DInstallerOutputDir={out}",
                    f"/DUninstallHelperSha256={'0' * 64}"], cwd=REPO, check=True)
    setup = out / f"Chudware-Setup-{VERSION}-x86_64.exe"

    generated = out / "payload.generated.wxs"
    write_payload_authoring(payload, sorted(EXECUTABLES + OTHERS), generated)
    msi = out / f"Chudware-{VERSION}-x86_64.msi"
    subprocess.run(wix_command(os.environ["WIX"], generated, msi, VERSION), cwd=REPO, check=True)
    if not msi.is_file():
        raise SystemExit("WiX produced no MSI")

    if not os.environ.get("CI"):
        return 0
    # A throwaway machine: install the stub and read back what Windows will show.
    target = out / "installed"
    subprocess.run([str(setup), "/VERYSILENT", "/NORESTART", f"/DIR={target}"], check=True)
    exe = target / "chudware.exe"
    expected = {
        (UNINSTALL_KEY, "DisplayName"): "Chudware",
        (UNINSTALL_KEY, "DisplayIcon"): str(exe),
        (UNINSTALL_KEY, "Publisher"): "Chudware contributors",
        (UNINSTALL_KEY, "Contact"): "support@chudware.com",
        (r"Software\Classes\.step+", ""): "Chudware.stepplus",
        (r"Software\Classes\Chudware.stepplus\DefaultIcon", ""): f"{exe},1",
        (r"Software\Classes\Chudware.stepplus\shell\open\command", ""): f'"{exe}" "%1"',
    }
    for (key, name), value in expected.items():
        found = registry(key, name)
        if found != value:
            raise SystemExit(f"{key} [{name}] is {found!r}, expected {value!r}")
    subprocess.run(["msiexec", "/a", str(msi), "/qn", f"TARGETDIR={out / 'msi'}"], check=True)
    print("both installers compiled; the installed metadata is what Windows will show")
    return 0


if __name__ == "__main__":
    sys.exit(main())
