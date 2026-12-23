"""Regression tests for services/mcp/office_tools.py (op-vocabulary sweep).

Pure-Python — no libchudware DLL required. Registers the tools on a throwaway
FastMCP and drives them against a tmp PDF.
"""
from __future__ import annotations

import asyncio
import json
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

_REPO_ROOT = str(Path(__file__).resolve().parents[2])
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)

from mcp.server.fastmcp import FastMCP  # noqa: E402

pypdf = pytest.importorskip("pypdf")

from services.mcp.office_tools import extract_office, register_office_tools  # noqa: E402


@pytest.fixture(autouse=True)
def _project_root(tmp_path, monkeypatch):
    """Outputs are jailed to the project root, like fs_write."""
    monkeypatch.setenv("CHUDWARE_FS_ROOT", str(tmp_path))
    yield


def _mcp() -> FastMCP:
    m = FastMCP("test-office")
    register_office_tools(m)
    return m


def _call(mcp: FastMCP, name: str, args: dict):
    _content, structured = asyncio.run(mcp.call_tool(name, args))
    out = structured.get("result") if isinstance(structured, dict) else structured
    return json.loads(out) if isinstance(out, str) else out


def _tiny_pdf(tmp_path: Path) -> str:
    writer = pypdf.PdfWriter()
    writer.add_blank_page(width=72, height=72)
    path = tmp_path / "in.pdf"
    with open(path, "wb") as f:
        writer.write(f)
    return str(path)


def _soffice() -> str:
    binary = shutil.which("soffice") or shutil.which("libreoffice")
    if not binary:
        pytest.skip("LibreOffice is not installed")
    return binary


def _convert_fixture(mcp: FastMCP, path: Path, target: str, out: Path | None = None) -> Path:
    result = _call(
        mcp,
        "office_convert",
        {"path": str(path), "to": target, **({"out": str(out)} if out else {})},
    )
    assert result["ok"], result
    return Path(result["path"])


def _legacy_fixture(path: Path, target: str) -> Path:
    proc = subprocess.run(
        [
            _soffice(),
            "--headless",
            "--convert-to",
            target,
            "--outdir",
            str(path.parent),
            str(path),
        ],
        capture_output=True,
        text=True,
        timeout=120,
    )
    converted = path.with_suffix(f".{target}")
    assert proc.returncode == 0 and converted.is_file(), proc.stderr
    return converted


def test_office_edit_pdf_unknown_op_names_the_closed_vocabulary(tmp_path):
    """Class-3/5: the old message was ``unknown op '<x>'`` and nothing else — it
    named neither the accepted vocabulary nor a hint to recover. The op space
    here is closed and tiny (rotate/delete/merge/set_metadata), so the error
    must say so."""
    path = _tiny_pdf(tmp_path)
    out = _call(_mcp(), "office_edit_pdf",
                {"path": path, "ops": [{"op": "resize"}]})
    assert out["ok"] is False
    assert out["reason"] == "invalid_op"
    assert "resize" in out["hint"]
    for word in ("rotate", "delete", "merge", "set_metadata"):
        assert word in out["hint"]


def test_office_edit_pdf_page_operations_keep_the_right_pages(tmp_path):
    from reportlab.pdfgen import canvas

    def pdf(name, *texts):
        path = tmp_path / name
        page = canvas.Canvas(str(path))
        for text in texts:
            page.drawString(72, 720, text)
            page.showPage()
        page.save()
        return str(path)

    mcp, out = _mcp(), str(tmp_path / "out.pdf")
    got = _call(mcp, "office_edit_pdf", {
        "path": pdf("a.pdf", "one", "two", "three"), "out_path": out, "ops": [
            {"op": "merge", "with_path": pdf("b.pdf", "four")},
            {"op": "delete", "page": 1},
            {"op": "rotate", "page": 0, "degrees": 90},
            {"op": "set_metadata", "title": "Pages"}]})
    assert got["ok"] and got["pages"] == 3
    read = _call(mcp, "office_read_pdf", {"path": out})
    assert [page["text"].strip() for page in read["pages"]] == ["one", "three", "four"]
    result = pypdf.PdfReader(out)
    assert [page.rotation for page in result.pages] == [90, 0, 0]
    assert result.metadata.title == "Pages"


def test_office_edit_pdf_reports_a_damaged_file(tmp_path):
    good, bad = _tiny_pdf(tmp_path), tmp_path / "bad.pdf"
    # The page list names an object that is not a page.
    bad.write_bytes(b"%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n"
                    b"2 0 obj<</Type/Pages/Count 1/Kids[3 0 R]>>endobj\n3 0 obj 7 endobj\n"
                    b"trailer<</Root 1 0 R>>\n%%EOF")
    for path, ops in ((str(bad), []), (good, [{"op": "merge", "with_path": str(bad)}])):
        got = _call(_mcp(), "office_edit_pdf",
                    {"path": path, "ops": ops, "out_path": str(tmp_path / "out.pdf")})
        assert got["ok"] is False and got["reason"] == "open_failed"


def test_office_edit_pdf_still_rejects_reflow_as_unsupported(tmp_path):
    """Recognized-but-unsupported ops (edit_text/replace_text/reflow) must keep
    their distinct ``unsupported_op`` reason, not fall into the generic
    unknown-op branch."""
    path = _tiny_pdf(tmp_path)
    out = _call(_mcp(), "office_edit_pdf",
                {"path": path, "ops": [{"op": "edit_text"}]})
    assert out["ok"] is False
    assert out["reason"] == "unsupported_op"


def test_office_extract_odf_formats_via_libreoffice(tmp_path):
    _soffice()
    docx = pytest.importorskip("docx")
    pptx = pytest.importorskip("pptx")
    openpyxl = pytest.importorskip("openpyxl")
    mcp = _mcp()

    word = docx.Document()
    word.add_paragraph("ODT fixture text")
    docx_path = tmp_path / "fixture.docx"
    word.save(docx_path)
    odt = _convert_fixture(mcp, docx_path, "odt")

    slides = pptx.Presentation()
    slide = slides.slides.add_slide(slides.slide_layouts[5])
    slide.shapes.add_textbox(0, 0, 1000000, 1000000).text = "ODP fixture text"
    pptx_path = tmp_path / "fixture.pptx"
    slides.save(pptx_path)
    odp = _convert_fixture(mcp, pptx_path, "odp")

    book = openpyxl.Workbook()
    book.active["A1"] = "ODS fixture text"
    xlsx_path = tmp_path / "fixture.xlsx"
    book.save(xlsx_path)
    ods = _convert_fixture(mcp, xlsx_path, "ods")

    for path, kind, text in (
        (odt, "odt", "ODT fixture text"),
        (odp, "odp", "ODP fixture text"),
        (ods, "ods", "ODS fixture text"),
    ):
        result = extract_office(str(path))
        assert result["ok"], result
        assert result["kind"] == kind
        assert text in result["text"]


def test_office_extract_legacy_ppt_and_xls_via_libreoffice(tmp_path):
    _soffice()
    pptx = pytest.importorskip("pptx")
    openpyxl = pytest.importorskip("openpyxl")
    mcp = _mcp()

    slides = pptx.Presentation()
    slide = slides.slides.add_slide(slides.slide_layouts[5])
    slide.shapes.add_textbox(0, 0, 1000000, 1000000).text = "legacy PPT text"
    pptx_path = tmp_path / "legacy.pptx"
    slides.save(pptx_path)
    ppt = _legacy_fixture(pptx_path, "ppt")

    book = openpyxl.Workbook()
    book.active["A1"] = "legacy XLS text"
    xlsx_path = tmp_path / "legacy.xlsx"
    book.save(xlsx_path)
    xls = _legacy_fixture(xlsx_path, "xls")

    ppt_result = extract_office(str(ppt))
    assert ppt_result["ok"], ppt_result
    assert ppt_result["kind"] == "ppt"
    assert "legacy PPT text" in ppt_result["text"]

    xls_result = extract_office(str(xls))
    assert xls_result["ok"], xls_result
    assert xls_result["kind"] == "xls"
    assert "legacy XLS text" in xls_result["text"]
    assert xls_result["sheets"][0]["rows"][0][0] == "legacy XLS text"


def test_office_convert_docx_odt_docx_round_trip(tmp_path):
    _soffice()
    docx = pytest.importorskip("docx")
    mcp = _mcp()
    source = tmp_path / "source.docx"
    doc = docx.Document()
    doc.add_paragraph("round-trip office text")
    doc.save(source)

    odt = _convert_fixture(mcp, source, "odt")
    restored = _convert_fixture(mcp, odt, "docx", tmp_path / "restored.docx")

    result = extract_office(str(restored))
    assert result["ok"], result
    assert "round-trip office text" in result["text"]


def test_soffice_paths_degrade_to_typed_converter_missing(tmp_path, monkeypatch):
    from services.installer.tool_setup import not_ready

    monkeypatch.setattr("services.deliverables.engines.soffice_bin", lambda: None)
    # Where first-start setup installs LibreOffice, the hint says it is on its way.
    hint = not_ready("LibreOffice", "install LibreOffice")
    missing = {}
    for suffix in ("odt", "odp", "ods", "ppt", "xls"):
        path = tmp_path / f"missing.{suffix}"
        path.write_bytes(b"not reached")
        missing[suffix] = extract_office(str(path))
    expected = {
        "ok": False,
        "reason": "converter_missing",
        "hint": hint,
    }
    assert missing == {suffix: expected for suffix in missing}
    odt = tmp_path / "missing.odt"

    converted = _call(
        _mcp(),
        "office_convert",
        {"path": str(odt), "to": "docx"},
    )
    assert converted == {
        "ok": False,
        "reason": "converter_missing",
        "hint": hint,
        "code": "converter_missing",
        "error": "converter_missing",
    }


def test_office_edit_docx_run_and_structural_edits_preserve_other_content(tmp_path):
    docx = pytest.importorskip("docx")
    source = tmp_path / "editable.docx"
    doc = docx.Document()
    first = doc.add_paragraph()
    first.add_run("prefix ")
    emphasized = first.add_run("replace me")
    emphasized.bold = True
    doc.add_paragraph("untouched paragraph")
    table = doc.add_table(rows=1, cols=1)
    table.cell(0, 0).text = "old cell"
    doc.save(source)

    result = _call(
        _mcp(),
        "office_edit_docx",
        {
            "path": str(source),
            "ops": [
                {
                    "op": "replace_run_text",
                    "paragraph_index": 0,
                    "run_index": 1,
                    "text": "replacement",
                },
                {
                    "op": "insert_paragraph_after",
                    "paragraph_index": 0,
                    "text": "inserted paragraph",
                },
                {
                    "op": "set_table_cell",
                    "table_index": 0,
                    "row": 0,
                    "column": 0,
                    "text": "new cell",
                },
                {
                    "op": "insert_heading",
                    "after_paragraph_index": 2,
                    "level": 2,
                    "text": "Inserted heading",
                },
            ],
        },
    )
    assert result["ok"], result

    edited = docx.Document(source)
    assert edited.paragraphs[0].text == "prefix replacement"
    assert edited.paragraphs[0].runs[0].text == "prefix "
    assert edited.paragraphs[0].runs[1].bold is True
    assert edited.paragraphs[1].text == "inserted paragraph"
    assert edited.paragraphs[2].text == "untouched paragraph"
    assert edited.paragraphs[3].text == "Inserted heading"
    assert edited.paragraphs[3].style.name == "Heading 2"
    assert edited.tables[0].cell(0, 0).text == "new cell"


def test_office_edit_pptx_edits_table_cell_without_touching_text_shape(tmp_path):
    pptx = pytest.importorskip("pptx")
    from pptx.util import Inches

    source = tmp_path / "table.pptx"
    prs = pptx.Presentation()
    slide = prs.slides.add_slide(prs.slide_layouts[5])
    text_shape = slide.shapes.add_textbox(Inches(1), Inches(1), Inches(2), Inches(1))
    text_shape.text = "untouched"
    table_shape = slide.shapes.add_table(
        1, 1, Inches(1), Inches(2), Inches(2), Inches(1)
    )
    table_shape.table.cell(0, 0).text = "old"
    prs.save(source)

    table_index = list(slide.shapes).index(table_shape)
    result = _call(
        _mcp(),
        "office_edit_pptx",
        {
            "path": str(source),
            "ops": [
                {
                    "slide": 0,
                    "shape_index": table_index,
                    "row": 0,
                    "column": 0,
                    "text": "new",
                }
            ],
        },
    )
    assert result["ok"], result

    edited = pptx.Presentation(source)
    assert edited.slides[0].shapes[table_index].table.cell(0, 0).text == "new"
    assert edited.slides[0].shapes[1].text == "untouched"


def test_preview_engine_classifies_convertible_html():
    from services.deliverables.engines import classify_ext

    assert classify_ext("html") == "text"


def test_office_tools_do_not_bypass_the_file_policy(tmp_path, monkeypatch, make_test_link):
    """They are reachable with fs_* and shell switched off, so they share fs_*'s rules."""
    mcp = _mcp()
    root = tmp_path / "project"
    root.mkdir()
    monkeypatch.setenv("CHUDWARE_FS_ROOT", str(root))
    outside = tmp_path / "config.json"
    outside.write_text('{"api_key": "secret"}', encoding="utf-8")
    escapes = [str(outside.with_suffix(".csv"))]
    try:
        (root / "link.csv").symlink_to(outside)
        escapes.append(str(root / "link.csv"))
    except OSError as exc:  # a file symlink needs Developer Mode or elevation on Windows
        if getattr(exc, "winerror", None) != 1314:
            raise
    # A linked directory leaves the root the same way and needs no privilege anywhere.
    (tmp_path / "elsewhere").mkdir()
    make_test_link(root / "linked", tmp_path / "elsewhere")
    (tmp_path / "elsewhere" / "data.csv").write_text("a,b\n", encoding="utf-8")
    escapes.append(str(root / "linked" / "data.csv"))
    keys = tmp_path / ".ssh"
    keys.mkdir()
    (keys / "notes.pdf").write_bytes(Path(_tiny_pdf(tmp_path)).read_bytes())

    # A plain-text reader cannot leave the root, directly or through a symlink.
    for name in ("office_read_csv", "office_extract"):
        for path in escapes:
            if path.endswith("config.csv"):
                Path(path).write_text("a,b\n", encoding="utf-8")
            got = _call(mcp, name, {"path": path})
            assert got["reason"] == "outside_workspace_root", (name, path, got)

    # No tool writes outside it: in place, or to an explicit destination.
    target = tmp_path / "authorized_keys"
    got = _call(mcp, "office_edit_csv", {"path": str(target), "rows": [["ssh-ed25519 AAAA x"]]})
    assert got["reason"] == "outside_workspace_root" and not target.exists()
    (root / "ok.csv").write_text("a\n", encoding="utf-8")
    got = _call(mcp, "office_edit_csv", {"path": str(root / "ok.csv"), "rows": [["x"]],
                                         "out_path": str(target)})
    assert got["reason"] == "outside_workspace_root" and not target.exists()
    got = _call(mcp, "office_edit_pdf", {"path": _tiny_pdf(tmp_path), "ops": [],
                                         "out_path": str(tmp_path / "out.pdf")})
    assert got["reason"] == "outside_workspace_root"

    # A document outside the project still opens, unless it sits in a credential location.
    assert _call(mcp, "office_read_pdf", {"path": _tiny_pdf(tmp_path)})["ok"]
    got = _call(mcp, "office_read_pdf", {"path": str(keys / "notes.pdf")})
    assert got["reason"] == "blocked_sensitive_path"
    got = _call(mcp, "office_edit_pdf", {
        "path": _tiny_pdf(tmp_path), "out_path": str(root / "merged.pdf"),
        "ops": [{"op": "merge", "with_path": str(keys / "notes.pdf")}]})
    assert got["reason"] == "blocked_sensitive_path"

    # Ordinary work inside the project is unaffected.
    assert _call(mcp, "office_edit_csv", {"path": "new.csv", "rows": [["1", "2"]],
                                          "header": ["a", "b"]})["ok"]
    assert _call(mcp, "office_read_csv", {"path": "new.csv"})["rows"] == [["1", "2"]]
