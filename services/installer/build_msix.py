"""Build the unsigned Microsoft Store upload from a signed Windows release payload."""
from __future__ import annotations

import argparse
import base64
import hashlib
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
from string import Template
import struct
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import unquote
from xml.sax.saxutils import escape
import zipfile
import zlib

from services.installer import payload_manifest as pm

REPO = Path(__file__).resolve().parents[2]


def store_version(version: str) -> str:
    # Reserve revision zero for the Store and leave room for pre-1.0 releases.
    if not re.fullmatch(r"(?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2}", version):
        raise ValueError("Store packages require a stable major.minor.patch release")
    major, minor, patch = map(int, version.split("."))
    if max(major + 1, minor, patch) > 65535:
        raise ValueError("release exceeds MSIX version limits")
    return f"{major + 1}.{minor}.{patch}.0"


def find_sdk_tool(name: str) -> str:
    tool = shutil.which(name)
    if tool:
        return tool
    kits = Path(os.environ["ProgramFiles(x86)"]) / "Windows Kits/10/bin"
    tools = sorted(kits.glob(f"10.0.*/x64/{name}"),
                   key=lambda p: tuple(map(int, p.parents[1].name.split("."))))
    if not tools:
        raise RuntimeError(f"Install the Windows SDK or put {name} on PATH")
    return str(tools[-1])


# One index for the whole package: the config MakePri generates splits it by scale for bundles.
PRI_CONFIG = """<?xml version="1.0" encoding="utf-8"?>
<resources targetOsVersion="10.0.0" majorVersion="1">
  <index root="\\" startIndexAt="\\">
    <default><qualifier name="Language" value="en-US" /><qualifier name="Scale" value="200" /></default>
    <indexer-config type="folder" foldernameAsQualifier="true" filenameAsQualifier="true" qualifierDelimiter="." />
  </index>
</resources>
"""


def stage_store_assets(root: Path) -> list[Path]:
    """Copy the icons to `root`/StoreAssets with every theme name Windows looks for. Without the
    unplated names the taskbar shrinks the icon onto a plate in the accent colour."""
    assets = root / "StoreAssets"
    shutil.copytree(REPO / "packaging/windows/StoreAssets", assets)
    for icon in list(assets.glob("AppList.targetsize-*.png")):
        for theme in ("unplated", "lightunplated"):
            shutil.copy(icon, icon.with_name(f"{icon.stem}_altform-{theme}.png"))
    return sorted(assets.iterdir())


def pack(mapping: Path, package: Path) -> None:
    """Run MakeAppx. It prints two lines per file, so its output is shown only when it fails."""
    done = subprocess.run([find_sdk_tool("makeappx.exe"), "pack", "/f", mapping, "/p", package, "/no"],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8",
                          errors="replace")
    if done.returncode:
        print(done.stdout[-8000:], flush=True)
        done.check_returncode()


def check_contents(package: Path, expected: dict[str, str]) -> None:
    """Check that *package* holds each file of the payload with the SHA-256 it was signed with.

    Every file is unpacked and hashed. zlib and hashlib release the GIL, so threads share the
    work; reading through ZipFile, 4 KB at a time on one thread, took twice as long as packing.
    """
    with zipfile.ZipFile(package) as archive:
        # MSIX stores OPC part names, including percent-encoded spaces.
        parts = {unquote(info.filename): info for info in archive.infolist()}
    # The largest files first, dealt out evenly.
    order = sorted(expected, key=lambda relative: -parts["Chudware/" + relative].file_size)
    workers = max(1, min(8, os.cpu_count() or 1))

    def check(mine: list[str]) -> None:
        with package.open("rb") as stream:
            for relative in mine:
                info = parts["Chudware/" + relative]
                stream.seek(info.header_offset)
                name, extra = struct.unpack("<26x2H", stream.read(30))
                stream.seek(name + extra, os.SEEK_CUR)
                data = stream.read(info.compress_size)
                if info.compress_type == zipfile.ZIP_DEFLATED:
                    data = zlib.decompress(data, -zlib.MAX_WBITS, info.file_size)
                if hashlib.sha256(data).hexdigest() != expected[relative]:
                    raise pm.PayloadManifestError(f"MSIX content mismatch for {relative}")

    with ThreadPoolExecutor(workers) as pool:
        list(pool.map(check, (order[start::workers] for start in range(workers))))


def build_msix(payload: Path, out: Path, *, version: str, release_public_key: str,
               name: str, publisher: str, publisher_display_name: str) -> Path:
    package_version = store_version(version)
    if not re.fullmatch(r"[A-Za-z0-9.-]{3,50}", name):
        raise ValueError("Use the Package/Identity/Name from Partner Center")
    if not publisher.startswith("CN=") or not publisher_display_name.strip():
        raise ValueError("Both Publisher and PublisherDisplayName are required")
    payload = payload.resolve(strict=True)
    manifest, canonical = pm.read_manifest(payload)
    if (manifest["platform"], manifest["arch"], manifest["version"]) != (
        "windows", "x86_64", version
    ):
        raise ValueError("Expected a Windows x86_64 payload matching the release version")
    signature = pm.verify_signature(
        key_id=manifest["key_id"], canonical_json=canonical,
        signature_path=payload / pm.SIGNATURE_NAME, public_key=release_public_key,
    )
    _, snapshots = pm.verify_manifest_payload(payload, canonical)
    expected = {file.path: file.sha256 for file in snapshots}
    expected[pm.MANIFEST_NAME] = hashlib.sha256(canonical).hexdigest()
    sig_bytes = (payload / pm.SIGNATURE_NAME).read_bytes()
    if sig_bytes.strip() != base64.b64encode(signature):
        raise pm.PayloadManifestError("payload signature changed during packaging")
    expected[pm.SIGNATURE_NAME] = hashlib.sha256(sig_bytes).hexdigest()

    out.mkdir(parents=True, exist_ok=True)
    artifact = out / f"Chudware-{version}-x64.msix"
    if artifact.exists():
        raise FileExistsError(artifact)
    template = Template((REPO / "packaging/windows/AppxManifest.xml").read_text("utf-8"))
    xml = template.substitute(
        name=name, version=package_version, publisher=escape(publisher, {'"': "&quot;"}),
        publisher_display_name=escape(publisher_display_name),
    )
    # Map the complete release under one directory, keeping MSIX metadata outside
    # the install root checked by Chudware. No second copy of the runtime is needed.
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        work = Path(tmp).resolve()
        appx = work / "AppxManifest.xml"
        appx.write_text(xml, encoding="utf-8")
        lines = ["[Files]", f'"{appx}" "AppxManifest.xml"']
        icons = work / "icons"
        for path in stage_store_assets(icons):
            lines.append(f'"{path}" "StoreAssets\\{path.name}"')
        config, resources = work / "priconfig.xml", work / "resources.pri"
        config.write_text(PRI_CONFIG, encoding="utf-8")
        subprocess.run([find_sdk_tool("makepri.exe"), "new", "/pr", icons, "/cf", config,
                        "/mn", appx, "/of", resources, "/o"], check=True)
        lines.append(f'"{resources}" "resources.pri"')
        for relative in expected:
            lines.append(f'"{payload / relative}" "Chudware\\{PureWindowsPath(relative)}"')
        mapping = work / "files.txt"
        mapping.write_text("\n".join(lines) + "\n", encoding="utf-8-sig")
        package = work / artifact.name
        pack(mapping, package)
        # Check the bytes that will actually be uploaded, including the two sidecars.
        check_contents(package, expected)
        package.rename(artifact)
    return artifact


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--payload", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    for arg in ("version", "release-public-key", "name", "publisher", "publisher-display-name"):
        parser.add_argument("--" + arg, required=True)
    print(build_msix(**vars(parser.parse_args())))
