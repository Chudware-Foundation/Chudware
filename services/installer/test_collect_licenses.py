"""The licence collector keeps every distinct text, under names the package manifest accepts."""

from __future__ import annotations

import importlib.util
from pathlib import Path

import pytest

from services.installer.payload_manifest import snapshot_payload

SCRIPT = Path(__file__).resolve().parents[2] / "packaging" / "collect_licenses.py"
spec = importlib.util.spec_from_file_location("collect_licenses", SCRIPT)
collect_licenses = importlib.util.module_from_spec(spec)
spec.loader.exec_module(collect_licenses)


def test_texts_whose_names_clash_are_all_kept(tmp_path):
    # SuiteSparse keeps a licence per component, named LICENSE.txt, License.txt and license.txt.
    texts = {"a/LICENSE.txt": "one", "b/License.txt": "two", "c/license.txt": "three",
             "d/License.txt": "two", "e/LICENSE": "four"}
    for name, content in texts.items():
        path = tmp_path / "source" / name
        path.parent.mkdir(parents=True)
        path.write_text(content, encoding="utf-8")
    out = tmp_path / "licenses"
    collect_licenses.copy_texts(tmp_path / "source", out, recursive=True)

    assert {path.name: path.read_text(encoding="utf-8") for path in out.iterdir()} == {
        "LICENSE.txt": "one", "License-2.txt": "two", "license-3.txt": "three", "LICENSE": "four"}
    snapshot_payload(tmp_path, [path.relative_to(tmp_path) for path in out.iterdir()])


def test_a_webview2_host_needs_its_licence_instead_of_cefs(tmp_path, monkeypatch):
    monkeypatch.setattr(collect_licenses, "REQUIRED", ())
    monkeypatch.setattr(collect_licenses, "REQUIRED_WINDOWS", ())
    build, host, out = tmp_path / "build", tmp_path / "host", tmp_path / "licenses"
    with pytest.raises(SystemExit, match="webview2"):
        collect_licenses.collect(build, host, None, out)

    sdk = host / "_deps" / "webview2-src"
    sdk.mkdir(parents=True)
    (sdk / "LICENSE.txt").write_text("sdk licence", encoding="utf-8")
    (sdk / "NOTICE.txt").write_text("sdk notice", encoding="utf-8")
    collect_licenses.collect(build, host, None, out)
    assert {path.name for path in (out / "webview2").iterdir()} == {"LICENSE.txt", "NOTICE.txt"}
    assert not (out / "cef").exists()
