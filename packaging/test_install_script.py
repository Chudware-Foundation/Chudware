"""packaging/linux/install.sh against a pretend release, with every outside command stubbed.

The script runs unchanged except for its pinned key, which a test key replaces.
"""
from __future__ import annotations

import base64
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ci_sign  # noqa: E402
import github_release_manifest  # noqa: E402
import sign_release  # noqa: E402

SCRIPT = HERE / "linux" / "install.sh"
VERSION = "9.8.7"
APPIMAGE = f"Chudware-{VERSION}-linux-x86_64.AppImage"
# Everything the script may call from the machine. PATH holds nothing else, so a test
# decides whether openssl, dnf or sudo exist.
TOOLS = ("awk", "cat", "chmod", "cp", "cut", "grep", "mkdir", "mktemp", "mv", "rm", "sed",
         "sha256sum", "tr", "wc")
SH = shutil.which("sh")
if SH and os.name == "nt":
    # Git's bin/sh.exe is a launcher that puts Git's own programs before the stubs on PATH;
    # the shell it starts is usr/bin/sh.exe.
    _shell = Path(SH).parent.parent / "usr" / "bin" / "sh.exe"
    SH = str(_shell) if _shell.is_file() else SH
needs_shell = pytest.mark.skipif(
    not SH or not shutil.which("openssl"), reason="needs a POSIX shell and OpenSSL")


def _spki(raw: bytes) -> str:
    return base64.b64encode(bytes.fromhex("302a300506032b6570032100") + raw).decode()


def test_the_script_pins_the_release_keys():
    pins = dict(re.findall(r"^        (release[\w-]*)\)\n\s+printf '%s' '([^']+)'",
                           SCRIPT.read_text(encoding="utf-8"), re.M))
    assert pins == {name: _spki(raw)
                    for name, raw in github_release_manifest.RELEASE_PUBLIC_KEYS.items()}


class Release:
    def __init__(self, root: Path):
        self.root = root
        self.assets = root / "assets"
        self.bin = root / "bin"
        self.log = root / "log"
        self.assets.mkdir()
        self.bin.mkdir()
        self.log.touch()
        self.key = Ed25519PrivateKey.generate()
        text = SCRIPT.read_text(encoding="utf-8")
        pin = _spki(github_release_manifest.RELEASE_PUBLIC_KEYS["release-ci-v1"])
        assert text.count(pin) == 1
        raw = self.key.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)
        self.script = root / "install.sh"
        self.script.write_text(text.replace(pin, _spki(raw)), encoding="utf-8", newline="\n")

        for name in TOOLS:
            self.stub(name, f'exec "{self._which(name)}" "$@"')
        self.stub("uname", '[ "$1" = "-m" ] && echo x86_64 || echo Linux')
        self.stub("id", "echo 0")
        # curl [options] [-o DEST] -- URL
        self.stub("curl", f'''dest=""
while [ "$#" -gt 1 ]; do [ "$1" = "-o" ] && dest="$2"; shift; done
file="{self.assets.as_posix()}/${{1##*/}}"
[ -f "$file" ] || exit 22
if [ -n "$dest" ]; then cat "$file" > "$dest"; else cat "$file"; fi''')
        self.openssl()

        (self.assets / APPIMAGE).write_bytes(b"appimage")
        (self.assets / "Chudware.amd64.deb").write_bytes(b"deb")
        (self.assets / "Chudware.x86_64.rpm").write_bytes(b"rpm")
        self.publish()

    @staticmethod
    def _which(name: str) -> str:
        found = shutil.which(name)
        assert found, name
        return Path(found).as_posix()

    def stub(self, name: str, body: str) -> None:
        path = self.bin / name
        path.write_text(f"#!/bin/sh\n{body}\n", encoding="utf-8", newline="\n")
        path.chmod(0o755)

    def openssl(self) -> None:
        self.stub("openssl", f'exec "{self._which("openssl")}" "$@"')

    def package_manager(self, *names: str) -> None:
        for name in names:
            self.stub(name, f'echo "{name} $*" >> "{self.log.as_posix()}"')

    def publish(self) -> None:
        digest = hashlib.sha256((self.assets / APPIMAGE).read_bytes()).hexdigest()
        request = ci_sign.artifact_preimage("release-ci-v1", VERSION, "linux", "x86_64", digest)
        (self.assets / "update-linux-x86_64.json").write_text(json.dumps({
            "version": VERSION, "platform": "linux", "arch": "x86_64",
            "key_id": "release-ci-v1", "sha256": digest,
            "size": (self.assets / APPIMAGE).stat().st_size,
            "signature": base64.b64encode(self.key.sign(request)).decode(),
        }, indent=2), encoding="utf-8")
        names = [APPIMAGE, "Chudware.amd64.deb", "Chudware.x86_64.rpm"]
        sums = "".join(
            f"{hashlib.sha256((self.assets / name).read_bytes()).hexdigest()}  {name}\n"
            for name in names).encode()
        (self.assets / "SHA256SUMS").write_bytes(sums)
        signature = sign_release.sign_request_with_key("checksums", sums, self.key)
        (self.assets / "SHA256SUMS.sig").write_bytes(base64.b64decode(signature))

    def install(self, *args: str, piped: bool = False) -> subprocess.CompletedProcess[str]:
        home = self.root / "home"
        home.mkdir(exist_ok=True)
        env = {"PATH": str(self.bin), "HOME": home.as_posix(), "TMPDIR": self.root.as_posix()}
        for name in ("SYSTEMROOT", "MSYSTEM"):
            if name in os.environ:
                env[name] = os.environ[name]
        command = [SH, "-s", "--", *args] if piped else [SH, self.script.as_posix(), *args]
        return subprocess.run(command, env=env, text=True, capture_output=True, timeout=120,
                              input=self.script.read_text(encoding="utf-8") if piped else "")

    @property
    def calls(self) -> str:
        return self.log.read_text(encoding="utf-8")


@pytest.fixture
def release(tmp_path: Path) -> Release:
    return Release(tmp_path)


@needs_shell
def test_a_signed_package_is_installed(release: Release):
    release.package_manager("dnf", "rpm")
    done = release.install()
    assert done.returncode == 0, done.stderr
    assert "Ed25519 signature on SHA256SUMS OK: release-ci-v1" in done.stdout
    assert re.search(r"^dnf install -y \S+/chudware\.rpm$", release.calls, re.M)
    assert not list(release.root.glob("chudware-install.*")), "the scratch directory is left over"


@needs_shell
def test_a_changed_checksum_list_installs_nothing(release: Release):
    release.package_manager("apt-get", "dpkg")
    # Someone who can replace release files swaps the package and its checksum.
    old = hashlib.sha256(b"deb").hexdigest()
    (release.assets / "Chudware.amd64.deb").write_bytes(b"bad")
    sums = release.assets / "SHA256SUMS"
    sums.write_bytes(sums.read_bytes().replace(
        old.encode(), hashlib.sha256(b"bad").hexdigest().encode()))
    done = release.install()
    assert done.returncode != 0
    assert "SHA256SUMS SIGNATURE VERIFICATION FAILED" in done.stderr
    assert release.calls == ""


@needs_shell
def test_an_older_release_list_does_not_pass_for_this_one(release: Release):
    release.package_manager("dnf")
    sums = (release.assets / "SHA256SUMS").read_bytes().replace(b"9.8.7", b"9.8.6")
    (release.assets / "SHA256SUMS").write_bytes(sums)
    (release.assets / "SHA256SUMS.sig").write_bytes(release.key.sign(sums))
    done = release.install("--format", "rpm")
    assert done.returncode != 0
    assert "disagree about" in done.stderr
    assert release.calls == ""


@needs_shell
def test_a_release_without_a_signature(release: Release):
    release.package_manager("dnf")
    (release.assets / "SHA256SUMS.sig").unlink()
    refused = release.install("--format", "rpm")
    assert refused.returncode != 0
    assert "--format appimage" in refused.stderr
    done = release.install("--prefix", (release.root / "prefix").as_posix())
    assert done.returncode == 0, done.stderr
    assert "Ed25519 artifact signature OK" in done.stdout
    assert (release.root / "prefix" / "chudware").read_bytes() == b"appimage"
    assert release.calls == ""


@needs_shell
@pytest.mark.parametrize("piped", [False, True])
def test_openssl_is_installed_when_missing(release: Release, piped: bool):
    (release.bin / "openssl").unlink()
    real = release._which("openssl")
    # The stub swallows stdin, as a package manager may: `curl | sh` must survive that.
    release.stub("dnf", f'''cat > /dev/null
echo "dnf $*" >> "{release.log.as_posix()}"
[ "$3" = openssl ] || exit 0
printf '#!/bin/sh\\nexec "{real}" "$@"\\n' > "{release.bin.as_posix()}/openssl"
chmod 755 "{release.bin.as_posix()}/openssl"''')
    done = release.install(piped=piped)
    assert done.returncode == 0, done.stderr
    assert release.calls.startswith("dnf install -y openssl\ndnf install -y ")


@needs_shell
def test_no_openssl_installs_nothing(release: Release):
    (release.bin / "openssl").unlink()
    release.package_manager("dnf")
    done = release.install()
    assert done.returncode != 0
    assert "Nothing has been installed" in done.stderr
    assert release.calls == "dnf install -y openssl\n"


def test_the_signer_takes_only_checksum_lists():
    line = b"0" * 64 + b"  Chudware.amd64.deb\n"
    sign_release.validate_request("checksums", line)
    for bad in (b"", b"\n", line[:-1], line + line, line.replace(b"  ", b" *"),
                line.replace(b"Chud", b"../Chud"), b"chudware-artifact-v1\0" + line):
        with pytest.raises(sign_release.SigningError):
            sign_release.validate_request("checksums", bad)
