"""The licence collector keeps every distinct text, under names the package manifest accepts."""

from __future__ import annotations

import importlib.util
from pathlib import Path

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
