from __future__ import annotations

import hashlib
import json
import os
import runpy
from pathlib import Path

import pytest

from services.installer import build_release, payload_manifest
from services.installer.payload_manifest import build_manifest


# The name the packer writes, so that a rename shows here.
_PYTHON_CODE = runpy.run_path(
    str(Path(__file__).resolve().parents[2] / "packaging/launcher/chudware_code.py"))["NAME"]
_REQUIRED = build_release.REQUIRED_WINDOWS_RUNTIME + build_release.REQUIRED_WINDOWS_BROWSER


def _runtime(tmp_path: Path, *, browser: bool = True) -> Path:
    root = tmp_path / "runtime"
    root.mkdir()
    for name in _REQUIRED if browser else build_release.REQUIRED_WINDOWS_RUNTIME:
        (root / name).write_bytes(name.encode())
    (root / "assets" / "icons").mkdir(parents=True)
    (root / "assets" / "icons" / "atlas.png").write_bytes(b"atlas")
    if not browser:
        return root
    (root / "locales").mkdir()
    (root / "locales" / "en-US.pak").write_bytes(b"locale")
    (root / "swiftshader").mkdir()
    (root / "swiftshader" / "vk_swiftshader.dll").write_bytes(b"vk")
    return root


# Third-party data a standalone sidecar folder carries beside its program.
_SIDECAR_DATA = ("python313.dll", "_ssl.pyd", "playwright/driver/package/cli.js",
                 "jedi/third_party/typeshed/stubs/braintree/braintree/test/nonces.pyi")


def _sidecars(tmp_path: Path) -> dict[str, Path]:
    result = {}
    for arg in ("hostd_bin", "uninstall_helper_bin"):
        path = tmp_path / f"{arg}.exe"
        path.write_bytes(arg.encode())
        result[arg] = path
    folder = tmp_path / "sidecars"
    for relative in _SIDECAR_DATA:
        (folder / relative).parent.mkdir(parents=True, exist_ok=True)
        (folder / relative).write_bytes(relative.encode())
    for arg, name in (("worker_bin", "chudware-worker"), ("mcp_bin", "chudware-mcp")):
        result[arg] = folder / f"{name}.exe"
        result[arg].write_bytes(b"multidist program")
    return result


def _sldprt_reader_files() -> set[str]:
    """The vendored native SolidWorks reader as build_release stages it."""
    root = build_release.REPO / "extern" / "sldprt"
    files: set[str] = set()
    for name in build_release.SLDPRT_PAYLOAD:
        source = root / name
        members = [p for p in source.rglob("*") if p.is_file()] if source.is_dir() else [source]
        files.update("sldprt/" + p.relative_to(root).as_posix() for p in members)
    return files


def test_windows_stage_and_manifest_own_complete_runtime_closure(
    tmp_path: Path,
) -> None:
    runtime = _runtime(tmp_path)
    dst = tmp_path / "payload"
    dst.mkdir()
    build_release.stage_compiled_payload(
        dst, host_bin=runtime / "chudware.exe", **_sidecars(tmp_path)
    )
    expected = {
        *(Path(name).as_posix() for name in _REQUIRED),
        "assets/icons/atlas.png",
        "locales/en-US.pak",
        "swiftshader/vk_swiftshader.dll",
        "chudware-hostd.exe",
        *(f"sidecars/{relative}" for relative in
          ("chudware-worker.exe", "chudware-mcp.exe", *_SIDECAR_DATA)),
        "omp_extension.ts",
        "omp_cad_system.md",
        "chudware-uninstall-helper.exe",
        "LICENSE",
        "THIRD_PARTY_NOTICES.md",
        *_sldprt_reader_files(),
    }
    actual = {p.relative_to(dst).as_posix() for p in dst.rglob("*") if p.is_file()}
    assert actual == expected
    manifest, canonical, _ = build_manifest(
        dst, version="1.2.3", platform="windows", arch="x86_64", key_id="release-v1"
    )
    assert {row["path"] for row in manifest["files"]} == expected
    by_path = {row["path"]: row for row in manifest["files"]}
    assert by_path["omp_extension.ts"]["kind"] == "resource"
    # The engine runs the geometry helper only from a manifest row of this kind.
    assert by_path["chudware-shape-build-worker.exe"]["kind"] == "worker"
    assert by_path["sidecars/chudware-worker.exe"]["kind"] == "worker"
    assert by_path["sidecars/chudware-mcp.exe"]["kind"] == "worker"
    assert by_path["sidecars/_ssl.pyd"]["kind"] == "library"
    (dst / "omp_extension.ts").write_bytes(b"tampered extension")
    with pytest.raises(payload_manifest.PayloadManifestError, match="do not match"):
        payload_manifest.verify_manifest_payload(dst, canonical)


@pytest.mark.parametrize("extension", [
    "omp_extension.ts", "usr/bin/omp_extension.ts", "Contents/MacOS/omp_extension.ts",
])
def test_only_signed_payload_extension_paths_allow_typescript(tmp_path: Path, extension: str) -> None:
    allowed = tmp_path / extension
    allowed.parent.mkdir(parents=True, exist_ok=True)
    allowed.write_text("trusted extension fixture")
    payload_manifest.reject_forbidden_customer_files(tmp_path)
    other = tmp_path / "other" / "omp_extension.ts"
    other.parent.mkdir()
    other.write_text("untrusted source fixture")
    with pytest.raises(payload_manifest.PayloadManifestError, match="source/debug artifact"):
        payload_manifest.reject_forbidden_customer_files(tmp_path)


@pytest.mark.parametrize("relative", ["services/worker_main.py", "__pycache__/x.pyc", "x.pdb"])
def test_sidecar_folders_still_refuse_python_source_and_debug_files(
    tmp_path: Path, relative: str
) -> None:
    stray = tmp_path / "sidecars" / relative
    stray.parent.mkdir(parents=True)
    stray.write_text("fixture")
    with pytest.raises(payload_manifest.PayloadManifestError, match="source/debug artifact"):
        payload_manifest.reject_forbidden_customer_files(tmp_path)


@pytest.mark.parametrize("runtime", ["sidecars/python", "usr/lib/chudware-python"])
def test_bundled_python_runtime_ships_python_files_but_only_bytecode_of_chudware(
    tmp_path: Path, runtime: str
) -> None:
    # The standard library and installed packages as published, test helpers included.
    for relative in ("Lib/json/__init__.py", "Lib/__pycache__/os.cpython-314.pyc",
                     "Lib/site-packages/numpy/testing/__init__.py",
                     "Lib/site-packages/langchain_core/prompts/base.py",
                     "Lib/site-packages/playwright/driver/package/cli.js",
                     "app/services/worker_main.pyc", "app/services/data.json"):
        path = tmp_path / runtime / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("fixture")
    payload_manifest.reject_forbidden_customer_files(tmp_path)
    for relative, refusal in (("app/services/worker_main.py", "source/debug artifact"),
                              ("app/services/__pycache__/x.pyc", "source/debug artifact"),
                              ("python314.pdb", "source/debug artifact"),
                              ("app/services/agent/prompts/system.md", "prompt/role source")):
        stray = tmp_path / runtime / relative
        stray.parent.mkdir(parents=True, exist_ok=True)
        stray.write_text("fixture")
        with pytest.raises(payload_manifest.PayloadManifestError, match=refusal):
            payload_manifest.reject_forbidden_customer_files(tmp_path)
        stray.unlink()


@pytest.mark.parametrize("runtime", ["sidecars/python", "usr/lib/chudware-python"])
def test_packed_python_code_is_a_library_in_every_payload(tmp_path: Path, runtime: str) -> None:
    code = tmp_path / runtime / _PYTHON_CODE
    code.parent.mkdir(parents=True)
    code.write_bytes(b"bytecode")
    (code.parent / "data.bin").write_bytes(b"data")
    manifest, canonical, _ = build_manifest(
        tmp_path, version="1.2.3", platform="windows", arch="x86_64", key_id="release-v1")
    kinds = {row["path"]: row["kind"] for row in manifest["files"]}
    assert kinds == {f"{runtime}/{_PYTHON_CODE}": "library", f"{runtime}/data.bin": "resource"}
    # Versions already installed read the list of an update, so the kinds stay the ones they know.
    assert payload_manifest.KINDS == {"executable", "library", "worker", "policy", "resource"}
    code.write_bytes(b"bytecodf")
    with pytest.raises(payload_manifest.PayloadManifestError, match="do not match"):
        payload_manifest.verify_manifest_payload(tmp_path, canonical)


@pytest.mark.parametrize("swap", ["worker_bin", "mcp_bin"])
def test_both_sidecar_programs_must_share_one_folder(tmp_path: Path, swap: str) -> None:
    runtime = _runtime(tmp_path)
    sidecars = _sidecars(tmp_path)
    elsewhere = tmp_path / "elsewhere" / sidecars[swap].name
    elsewhere.parent.mkdir()
    elsewhere.write_bytes(b"multidist program")
    sidecars[swap] = elsewhere
    dst = tmp_path / "payload"
    dst.mkdir()
    with pytest.raises(RuntimeError, match="not found or unsafe"):
        build_release.stage_compiled_payload(dst, host_bin=runtime / "chudware.exe", **sidecars)


@pytest.mark.parametrize(
    "missing", ["libcef.dll", "chudware.dll", "chudware_cef_helper.dll",
                "chudware-shape-build-worker.exe", "assets", "locales"]
)
def test_windows_stage_fails_closed_on_missing_runtime_closure(
    tmp_path: Path, missing: str
) -> None:
    runtime = _runtime(tmp_path)
    target = runtime / missing
    if target.is_dir():
        import shutil

        shutil.rmtree(target)
    else:
        target.unlink()
    dst = tmp_path / "payload"
    dst.mkdir()
    with pytest.raises(RuntimeError, match="incomplete Windows GUI runtime"):
        build_release.stage_compiled_payload(
            dst, host_bin=runtime / "chudware.exe", **_sidecars(tmp_path)
        )
    assert not (dst / "payload-manifest.v1.json").exists()


def test_browserless_stage_takes_a_runtime_without_cef(tmp_path: Path) -> None:
    runtime = _runtime(tmp_path, browser=False)
    dst = tmp_path / "payload"
    dst.mkdir()
    build_release.stage_compiled_payload(
        dst, host_bin=runtime / "chudware.exe", **_sidecars(tmp_path), bundled_browser=False
    )
    staged = {p.relative_to(dst).as_posix() for p in dst.rglob("*") if p.is_file()}
    assert set(build_release.REQUIRED_WINDOWS_RUNTIME) <= staged
    assert "assets/icons/atlas.png" in staged
    assert not staged & set(build_release.REQUIRED_WINDOWS_BROWSER)


@pytest.mark.parametrize("stray", [
    *build_release.REQUIRED_WINDOWS_BROWSER, *build_release.OPTIONAL_WINDOWS_BROWSER,
    "libGLESv2.dll", "locales/en-US.pak", "locales/", "sub/libcef.dll",
])
def test_browserless_stage_fails_on_any_cef_file(tmp_path: Path, stray: str) -> None:
    runtime = _runtime(tmp_path, browser=False)
    path = runtime / stray
    if stray.endswith("/"):
        path.mkdir()
    else:
        path.parent.mkdir(exist_ok=True)
        path.write_bytes(b"chromium")
    dst = tmp_path / "payload"
    dst.mkdir()
    with pytest.raises(RuntimeError, match="bundled browser files"):
        build_release.stage_compiled_payload(
            dst, host_bin=runtime / "chudware.exe", **_sidecars(tmp_path), bundled_browser=False
        )
    assert not any(dst.iterdir())


@pytest.mark.parametrize("missing", ["chudware-shape-build-worker.exe", "vcruntime140.dll", "assets"])
def test_browserless_stage_still_needs_the_rest(tmp_path: Path, missing: str) -> None:
    runtime = _runtime(tmp_path, browser=False)
    (runtime / missing).rename(tmp_path / "elsewhere")
    dst = tmp_path / "payload"
    dst.mkdir()
    with pytest.raises(RuntimeError, match="incomplete Windows GUI runtime"):
        build_release.stage_compiled_payload(
            dst, host_bin=runtime / "chudware.exe", **_sidecars(tmp_path), bundled_browser=False
        )


def test_a_runtime_without_cef_is_incomplete_by_default(tmp_path: Path) -> None:
    runtime = _runtime(tmp_path, browser=False)
    dst = tmp_path / "payload"
    dst.mkdir()
    with pytest.raises(RuntimeError, match="incomplete Windows GUI runtime.*libcef.dll"):
        build_release.stage_compiled_payload(
            dst, host_bin=runtime / "chudware.exe", **_sidecars(tmp_path)
        )


@pytest.mark.parametrize(
    "relative", ["debug.pdb", "source.cpp", ".git/config", "assets/test_fixture.dat"]
)
def test_windows_stage_excludes_debug_source_and_repo_metadata(
    tmp_path: Path, relative: str
) -> None:
    runtime = _runtime(tmp_path)
    forbidden = runtime / relative
    forbidden.parent.mkdir(parents=True, exist_ok=True)
    forbidden.write_bytes(b"forbidden")
    dst = tmp_path / "payload"
    dst.mkdir()
    build_release.stage_compiled_payload(
        dst, host_bin=runtime / "chudware.exe", **_sidecars(tmp_path)
    )
    assert not (dst / relative).exists()


def test_snapshot_survives_a_metadata_change_that_settles(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """A file whose timestamps settle late must still be snapshotted.

    Windows reported one mtime through the path and another through the handle
    for a freshly copied DLL, which failed a byte-correct release. Only a
    transient disagreement is tolerated: the accepted snapshot is still proven
    self-consistent.
    """
    root = tmp_path / "payload"
    root.mkdir()
    (root / "chudware.exe").write_bytes(b"payload bytes")
    real_fstat = os.fstat
    calls = {"n": 0}

    def flaky_fstat(descriptor: int) -> os.stat_result:
        calls["n"] += 1
        result = real_fstat(descriptor)
        if calls["n"] == 1:
            fields = list(result)
            fields[8] = fields[8] + 5  # st_mtime the path stat did not see yet
            return os.stat_result(fields)
        return result

    monkeypatch.setattr(payload_manifest.os, "fstat", flaky_fstat)
    snapshot = payload_manifest._snapshot_file(root, "chudware.exe", "executable")
    assert calls["n"] > 1
    assert snapshot.size == len(b"payload bytes")
    assert snapshot.sha256 == hashlib.sha256(b"payload bytes").hexdigest()


def _restat(result: os.stat_result, **overrides: int) -> os.stat_result:
    """Rebuild a stat_result, keeping the nanosecond fields intact."""
    fields = list(result)
    named = {
        "st_atime": result.st_atime,
        "st_mtime": result.st_mtime,
        "st_ctime": result.st_ctime,
        "st_atime_ns": result.st_atime_ns,
        "st_mtime_ns": result.st_mtime_ns,
        "st_ctime_ns": result.st_ctime_ns,
    }
    for name, value in overrides.items():
        index = {"st_mode": 0, "st_ino": 1, "st_dev": 2, "st_size": 6}.get(name)
        if index is None:
            named[name] = value
        else:
            fields[index] = value
    return os.stat_result(fields, named)


def test_snapshot_tolerates_the_windows_cross_api_file_id(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """os.stat() and os.fstat() disagree about identity for the same Windows file.

    The path form reports FileIdInfo and the copy's creation time; the handle
    form reports the older 64-bit index and NTFS's tunneled creation time. Both
    disagreements were observed on the release runner and rejected every payload
    file, so no Windows release could be staged. Every other field is still
    compared, and a real content change still fails.
    """
    root = tmp_path / "payload"
    root.mkdir()
    (root / "FreeImage.dll").write_bytes(b"dll bytes")
    real_fstat = os.fstat

    def other_flavour_fstat(descriptor: int) -> os.stat_result:
        result = real_fstat(descriptor)
        return _restat(
            result,
            st_ino=result.st_ino + 2**64,
            st_dev=result.st_dev + 1,
            st_ctime_ns=result.st_ctime_ns - 864_000_000_000,
            st_mode=result.st_mode & ~0o111,
        )

    monkeypatch.setattr(payload_manifest.os, "fstat", other_flavour_fstat)
    monkeypatch.setattr(
        payload_manifest, "_CROSS_FLAVOUR_IGNORED", ("dev", "ino", "ctime_ns", "mode")
    )
    snapshot = payload_manifest._snapshot_file(
        root, "FreeImage.dll", "library", attempts=1
    )
    assert snapshot.sha256 == hashlib.sha256(b"dll bytes").hexdigest()

    monkeypatch.setattr(payload_manifest, "_CROSS_FLAVOUR_IGNORED", ())
    with pytest.raises(payload_manifest.PayloadManifestError, match="ino="):
        payload_manifest._snapshot_file(root, "FreeImage.dll", "library", attempts=1)


@pytest.mark.parametrize("channel", ["beta", "stable"])
@pytest.mark.parametrize("mode", ["finalize", "finalize-with-override", "discover", "override"])
def test_installer_request_uses_resolved_release_version(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys, channel: str, mode: str
) -> None:
    """Exercise CLI completion and real signing-request bytes, not native signing."""
    version = "1.2.3" if channel == "stable" else "1.2.3-beta.4"
    monkeypatch.setenv("CHUDWARE_RELEASE_CHANNEL", channel)
    payload = tmp_path / "Chudware"
    payload.mkdir()
    def finalized(*_args, **_kwargs):
        return {"dist": str(payload), "version": version, "key_id": "release-v1"}
    def staged(*_args, **kwargs):
        assert kwargs["version"] == version
        return {"dist": str(payload), "key_id": "release-v1"}
    def compiled(_out, staged_payload, resolved_version, _public_key):
        assert staged_payload == payload
        assert resolved_version == version
        artifact = tmp_path / f"Chudware-Setup-{resolved_version}-x86_64.exe"
        artifact.write_bytes(b"disposable installer fixture")
        return artifact
    monkeypatch.setattr(build_release, "finalize_prepared_payload", finalized)
    monkeypatch.setattr(build_release, "build", staged)
    monkeypatch.setattr(build_release, "compile_installer", compiled)
    monkeypatch.setattr(build_release, "read_built_version", lambda: version)
    arguments = ["--out", str(tmp_path), "--release-public-key", "disposable"]
    if mode.startswith("finalize"):
        arguments += ["--finalize-signing", str(tmp_path / "disposable.sig")]
        if mode == "finalize-with-override":
            # Prepared signed payload identity remains authoritative.
            arguments += ["--version", "9.9.9"]
    elif mode == "override":
        arguments += ["--version", version]
    assert build_release.main(arguments) == 0
    result = json.loads(capsys.readouterr().out)
    assert result["version"] == version
    artifact = Path(result["installer"])
    request = Path(result["artifact_signing_request"]).read_bytes().split(b"\0")
    assert request == [
        b"chudware-artifact-v1", b"release-v1", version.encode("ascii"),
        b"windows", b"x86_64", hashlib.sha256(artifact.read_bytes()).hexdigest().encode("ascii"),
    ]


def test_failed_installer_builder_emits_no_artifact_request(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    payload = tmp_path / "Chudware"
    payload.mkdir()
    monkeypatch.setattr(
        build_release, "finalize_prepared_payload",
        lambda *_args, **_kwargs: {"dist": str(payload), "version": "1.2.3", "key_id": "release-v1"},
    )
    def failed(*_args, **_kwargs):
        raise RuntimeError("disposable native builder failure")
    monkeypatch.setattr(build_release, "compile_installer", failed)
    assert build_release.main([
        "--out", str(tmp_path), "--finalize-signing", str(tmp_path / "disposable.sig"),
        "--release-public-key", "disposable",
    ]) == 1
    assert not list(tmp_path.rglob("*.artifact-signing-request.bin"))


def test_msi_compiles_beside_the_installer_from_the_finalized_payload(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys
) -> None:
    from services.installer import build_msi

    payload = tmp_path / "Chudware"
    payload.mkdir()
    monkeypatch.setattr(
        build_release, "finalize_prepared_payload",
        lambda *_args, **_kwargs: {"dist": str(payload), "version": "1.2.3", "key_id": "release-v1"},
    )
    def compiled(out, staged_payload, version, _public_key):
        artifact = out / f"Chudware-Setup-{version}-x86_64.exe"
        artifact.write_bytes(b"disposable installer fixture")
        return artifact
    calls = []
    def msi(staged_payload, out, *, version, release_public_key, wix):
        calls.append((staged_payload, out, version, release_public_key, wix))
        return out / f"Chudware-{version}-x86_64.msi"
    monkeypatch.setattr(build_release, "compile_installer", compiled)
    monkeypatch.setattr(build_msi, "build_msi", msi)
    dist = tmp_path / "dist"
    assert build_release.main([
        "--out", str(tmp_path), "--finalize-signing", str(tmp_path / "disposable.sig"),
        "--release-public-key", "disposable", "--version", "1.2.3",
        "--msi-out", str(dist), "--wix", "wix.exe",
    ]) == 0
    # The MSI still checks the signed manifest against the release's own version.
    assert calls == [(payload, dist, "1.2.3", "disposable", Path("wix.exe"))]
    result = json.loads(capsys.readouterr().out)
    assert result["msi"] == str(dist / "Chudware-1.2.3-x86_64.msi")
    assert Path(result["installer"]).is_file()


def test_msi_build_needs_the_installer_build(tmp_path: Path, capsys) -> None:
    assert build_release.main([
        "--out", str(tmp_path), "--payload-only", "--msi-out", str(tmp_path / "dist"),
    ]) == 1
    assert "--msi-out" in capsys.readouterr().err
