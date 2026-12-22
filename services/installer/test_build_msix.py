import base64
import hashlib
import subprocess
import sys
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path, PureWindowsPath

import pytest
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from services.installer import build_msix, payload_manifest as pm


def test_store_version_order():
    assert build_msix.store_version("0.3.2") == "1.3.2.0"
    assert build_msix.store_version("1.0.0") == "2.0.0.0"


@pytest.mark.parametrize("version", ["0.3.2-rc.17", "1.2", "65535.0.0", "0.65536.1", "1.0.01"])
def test_invalid_store_versions(version):
    with pytest.raises(ValueError):
        build_msix.store_version(version)


@pytest.fixture
def release(tmp_path: Path):
    payload = tmp_path / "signed payload"
    (payload / "assets").mkdir(parents=True)
    (payload / "chudware.exe").write_bytes(b"fixture")
    (payload / "assets/model data.bin").write_bytes(b"model")
    _, canonical, _ = pm.build_manifest(
        payload, version="0.3.2", platform="windows", arch="x86_64", key_id="test"
    )
    pm.write_manifest(payload, canonical)
    key = Ed25519PrivateKey.generate()
    signature = key.sign(pm.payload_signature_preimage("test", canonical))
    (payload / pm.SIGNATURE_NAME).write_bytes(base64.b64encode(signature) + b"\n")
    return dict(
        payload=payload, out=tmp_path / "upload", version="0.3.2",
        release_public_key=base64.b64encode(key.public_key().public_bytes_raw()).decode(),
        name="Example.Chudware", publisher="CN=Example", publisher_display_name="Test & Co",
    )


def test_reject_wrong_release_or_modified_payload(release):
    with pytest.raises(ValueError, match="matching"):
        build_msix.build_msix(**{**release, "version": "1.0.0"})
    (release["payload"] / "chudware.exe").write_bytes(b"changed")
    with pytest.raises(pm.PayloadManifestError):
        build_msix.build_msix(**release)
    assert not release["out"].exists()


def test_the_finished_package_is_checked_file_by_file(tmp_path):
    files = {"stored.bin": b"abc" * 9, "with space/packed.bin": b"abc" * 100_000, "empty": b""}
    package = tmp_path / "package.msix"
    with zipfile.ZipFile(package, "w") as archive:
        for name, data in files.items():
            archive.writestr("Chudware/" + name.replace(" ", "%20"), data,
                             zipfile.ZIP_STORED if name == "stored.bin" else zipfile.ZIP_DEFLATED)
    digests = {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}
    build_msix.check_contents(package, digests)
    for name in files:
        with pytest.raises(pm.PayloadManifestError, match="content mismatch"):
            build_msix.check_contents(package, {**digests, name: hashlib.sha256(b"other").hexdigest()})
    with pytest.raises(KeyError):
        build_msix.check_contents(package, {**digests, "missing": digests["empty"]})


@pytest.mark.skipif(sys.platform != "win32", reason="Requires the Windows SDK")
def test_makeappx(release):
    package = build_msix.build_msix(**release)
    with zipfile.ZipFile(package) as archive:
        assert "AppxSignature.p7x" not in archive.namelist()
        xml = ET.fromstring(archive.read("AppxManifest.xml"))
        assert xml.find("{*}Identity").attrib == {
            "Name": release["name"], "Publisher": release["publisher"],
            "Version": "1.3.2.0", "ProcessorArchitecture": "x64",
        }
        assert xml.findtext(".//{*}PublisherDisplayName") == "Test & Co"
        app = xml.find(".//{*}Application")
        assert app.get("EntryPoint") == "Windows.FullTrustApplication"
        assert app.get("Executable").replace("\\", "/") in archive.namelist()
        # Every logo the manifest names must exist, and the index must know every variant.
        names = {Path(n).name for n in archive.namelist() if n.startswith("StoreAssets/")}
        wanted = {v for e in xml.iter() for v in (*e.attrib.values(), (e.text or "").strip())
                  if v.startswith("StoreAssets\\")}
        assert len(wanted) == 7
        for logo in wanted:
            assert any(n.startswith(PureWindowsPath(logo).stem + ".") for n in names), logo
        for size in (16, 24, 32, 48, 256):
            for theme in ("", "_altform-unplated", "_altform-lightunplated"):
                assert f"AppList.targetsize-{size}{theme}.png" in names
    unpacked = package.parent / "unpacked"
    subprocess.run([build_msix.find_sdk_tool("makeappx.exe"), "unpack", "/p", package, "/d", unpacked],
                   check=True)
    for path in release["payload"].rglob("*"):
        if path.is_file():
            relative = path.relative_to(release["payload"])
            assert (unpacked / "Chudware" / relative).read_bytes() == path.read_bytes()
    dump = package.parent / "resources.xml"
    subprocess.run([build_msix.find_sdk_tool("makepri.exe"), "dump", "/if",
                    unpacked / "resources.pri", "/of", dump], check=True)
    indexed = {PureWindowsPath(e.text).name for e in ET.parse(dump).iter("Value")}
    assert indexed == names
