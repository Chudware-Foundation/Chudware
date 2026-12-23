"""MCP tools for extracting, converting, and narrowly editing Office documents.

The in-process readers use the pinned deliverables-pack libraries (python-pptx, openpyxl,
python-docx, pypdfium2, and pypdf). LibreOffice is the sanctioned subprocess bridge for
legacy and OpenDocument extraction, legacy .doc edits, and general office conversion.

Read path prefers ``office_oxide`` (https://github.com/yfedoseev/office_oxide — MIT/Apache-2.0,
pip ``office-oxide``) for fast native text extraction when installed; falls back to the Python
libs above. No new in-process parser is written for any format.

Envelope: ``{ok:true, …}`` | ``{ok:false, reason, hint}`` — never a traceback (mirrors
plm_tools.py's ``_err``/``_ok``). Every tool lazily imports its backing library per call so the
MCP server boots even when a library is momentarily absent; missing libraries degrade to
``reason:"engine_missing"``, a missing ``soffice``/``libreoffice`` binary degrades to
``reason:"converter_missing"`` (same code services/deliverables/engines.py uses), and PDF ops that would
require real text-content reflow degrade to ``reason:"unsupported_op"``.

FROZEN contract (contracts/office.md) — ``office_extract`` exists BOTH as an MCP tool below
AND as the ``office_extract`` worker RPC (``services/agent/worker_rpc.py``) the host's AI-tab
``docs_panel`` calls via ``st.rpc.call``. Both call the SAME module-level :func:`extract_office`
so the read logic lives exactly once.

Registration: ``register_office_tools(mcp)`` adds the per-format read/edit tools,
``office_extract``, and ``office_convert``.

Write limits (see contracts/office.md for the full list): .doc edits round-trip lossily through
LibreOffice; .pptx edits are shape/text/table content only (no layout/theme/animation); .pdf
edits are page-level only (rotate/delete/merge/metadata) — no text reflow; .xlsm preserves the
VBA project as an opaque blob (macro *code* is never read or edited, only cell/sheet data).
"""
from __future__ import annotations

import csv
import os
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Any

from services.outside_env import outside_env

from ._envelopes import compact_err as _err, sorted_ok as _ok
from .cad_common import coerce_json_or_repr, require_list, require_mapping


# Kinds whose reader returns a file's text verbatim, so it can read any text file.
_TEXT_KINDS = {"csv"}


def _admit(path: str, *, write: bool = False, text: bool = False) -> tuple[str, str | None]:
    """Apply the agent file policy to a tool path: ``(path to use, refusal or None)``.

    These tools are reachable with the fs and shell families switched off, so they must not
    be a way around them. A destination, and a source read back as plain text, get fs_*'s
    project-root jail. Other sources are parsed as a document format; they only get the
    credential denylist, so a datasheet outside the project still opens.
    """
    from . import fs_tools  # noqa: PLC0415 — heavy module, only needed on a call

    if not isinstance(path, str) or not path.strip():
        return path, _err("invalid_path", "path must be a non-empty string")
    if write or text:
        target, blocked = fs_tools._canonical_target(path, allow_missing=write, read=not write)
        if blocked is not None:
            return path, _err(str(blocked.get("reason") or "blocked_path"),
                              str(blocked.get("hint") or blocked.get("error") or ""))
        return str(target), None
    if fs_tools._is_sensitive_path(Path(os.path.realpath(Path(path).expanduser()))):
        return path, _err("blocked_sensitive_path",
                          f"{path} resolves into a credential/key location")
    return path, None


def _admit_edit(path: str, out_path: str, *, text: bool = False) -> tuple[str, str, str | None]:
    """:func:`_admit` for an edit tool that writes *out_path*, or *path* in place."""
    if not out_path:
        path, refused = _admit(path, write=True)
        return path, "", refused
    path, refused = _admit(path, text=text)
    if refused:
        return path, out_path, refused
    out_path, refused = _admit(out_path, write=True)
    return path, out_path, refused


def _to_envelope(result: dict) -> str:
    """Turn a plain {ok,...} dict (as returned by the shared extraction/helper functions)
    into the standard §0 JSON envelope string."""
    if result.get("ok"):
        return _ok(**{k: v for k, v in result.items() if k != "ok"})
    return _err(result.get("reason", "error"), result.get("hint", ""))


def _kind_for(path: str) -> str:
    return Path(path).suffix.lower().lstrip(".")


# --------------------------------------------------------------------------- pptx

def _pptx_module():
    from pptx import Presentation  # noqa: PLC0415

    return Presentation


def _extract_pptx(path: str) -> dict:
    try:
        Presentation = _pptx_module()
    except ImportError:
        return {"ok": False, "reason": "engine_missing", "hint": "python-pptx is not installed"}
    try:
        prs = Presentation(path)
    except Exception as exc:  # noqa: BLE001
        return {"ok": False, "reason": "open_failed", "hint": str(exc)}
    lines: list[str] = []
    for i, slide in enumerate(prs.slides):
        lines.append(f"# Slide {i + 1}")
        for shape in slide.shapes:
            if shape.has_text_frame and shape.text_frame.text.strip():
                lines.append(shape.text_frame.text)
            if shape.has_table:
                for row in shape.table.rows:
                    lines.append(" | ".join(cell.text for cell in row.cells))
        if slide.has_notes_slide:
            notes = slide.notes_slide.notes_text_frame.text
            if notes.strip():
                lines.append(f"(notes: {notes})")
    return {"ok": True, "kind": "pptx", "text": "\n".join(lines)}


# --------------------------------------------------------------------------- xlsx / xlsm

def _openpyxl_module():
    import openpyxl  # noqa: PLC0415

    return openpyxl


def _jsonable_cell(value: Any) -> Any:
    """openpyxl hands back datetime/Decimal/etc for typed cells — JSON only accepts the
    primitives, so anything else is stringified."""
    if value is None or isinstance(value, (str, int, float, bool)):
        return value
    return str(value)


def _extract_xlsx(path: str, keep_vba: bool) -> dict:
    try:
        openpyxl = _openpyxl_module()
    except ImportError:
        return {"ok": False, "reason": "engine_missing", "hint": "openpyxl is not installed"}
    try:
        wb = openpyxl.load_workbook(path, data_only=True, keep_vba=keep_vba)
    except Exception as exc:  # noqa: BLE001
        return {"ok": False, "reason": "open_failed", "hint": str(exc)}
    sheets = []
    lines: list[str] = []
    for ws in wb.worksheets:
        rows = [[_jsonable_cell(v) for v in row] for row in ws.iter_rows(values_only=True)]
        sheets.append({"name": ws.title, "rows": rows})
        lines.append(f"# {ws.title}")
        for row in rows:
            lines.append(", ".join("" if v is None else str(v) for v in row))
    return {"ok": True, "kind": "xlsm" if keep_vba else "xlsx", "text": "\n".join(lines),
            "sheets": sheets}


# --------------------------------------------------------------------------- csv

def _extract_csv(path: str) -> dict:
    try:
        with open(path, newline="", encoding="utf-8") as f:
            rows = list(csv.reader(f))
    except Exception as exc:  # noqa: BLE001
        return {"ok": False, "reason": "open_failed", "hint": str(exc)}
    return {"ok": True, "kind": "csv", "text": "\n".join(", ".join(row) for row in rows)}


# --------------------------------------------------------------------------- pdf

def _pdf_error(exc: Exception) -> dict:
    """Classify a PDF open failure: password-protected files get their own reason with an
    actionable hint instead of a generic open_failed."""
    if "password" in str(exc).lower():
        return {"ok": False, "reason": "password_protected",
                 "hint": "PDF is password-protected — decrypt it first "
                         "(e.g. qpdf --decrypt in.pdf out.pdf), then read the output"}
    return {"ok": False, "reason": "open_failed", "hint": str(exc)}


def _parse_page_range(spec: str, count: int) -> list[int]:
    """Parse a 1-based page-range spec ("1-3,5") into a 0-based page-index list.
    Empty spec = every page."""
    if not spec:
        return list(range(count))
    idxs: list[int] = []
    for part in spec.split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            a, b = part.split("-", 1)
            idxs.extend(range(int(a) - 1, int(b)))
        else:
            idxs.append(int(part) - 1)
    return [i for i in idxs if 0 <= i < count]


def _extract_pdf(path: str) -> dict:
    try:
        import pypdfium2 as pdfium  # noqa: PLC0415
    except ImportError:
        return {"ok": False, "reason": "engine_missing", "hint": "pypdfium2 is not installed"}
    try:
        doc = pdfium.PdfDocument(str(path))
    except Exception as exc:  # noqa: BLE001
        return _pdf_error(exc)
    try:
        lines: list[str] = []
        for i in range(len(doc)):
            lines.append(f"# Page {i + 1}")
            lines.append(doc[i].get_textpage().get_text_range())
    finally:
        doc.close()
    return {"ok": True, "kind": "pdf", "text": "\n".join(lines)}


# --------------------------------------------------------------------------- docx

def _docx_module():
    import docx  # noqa: PLC0415

    return docx


def _read_docx_structured(path: str) -> dict:
    try:
        docx = _docx_module()
    except ImportError:
        return {"ok": False, "reason": "engine_missing", "hint": "python-docx is not installed"}
    try:
        doc = docx.Document(path)
    except Exception as exc:  # noqa: BLE001
        return {"ok": False, "reason": "open_failed", "hint": str(exc)}
    paragraphs = [p.text for p in doc.paragraphs]
    tables = [[[cell.text for cell in row.cells] for row in t.rows] for t in doc.tables]
    return {"ok": True, "paragraphs": paragraphs, "tables": tables}


def _extract_docx(path: str) -> dict:
    structured = _read_docx_structured(path)
    if not structured.get("ok"):
        return structured
    lines = list(structured["paragraphs"])
    for table in structured["tables"]:
        for row in table:
            lines.append(" | ".join(row))
    return {"ok": True, "kind": "docx", "text": "\n".join(lines)}


def _apply_docx_ops(doc, ops: list) -> int | dict:
    """Apply the lossless python-docx operation subset to an open document.

    Existing whole-paragraph replacement and ``append_paragraph`` behavior is retained.
    New operations only mutate the addressed run, insertion point, or table cell; python-docx
    features without a safe structural edit primitive (headers, fields, drawings, and text
    boxes) are explicitly refused.
    """
    if ops:
        try:
            ops = require_list(
                ops,
                "ops",
                'a list of docx ops, e.g. [{"op":"replace_run_text",'
                '"paragraph_index":0,"run_index":0,"text":"..."}]',
            )
        except ValueError as exc:
            return {"ok": False, "reason": "invalid_op", "hint": str(exc)}
    else:
        ops = []

    def _index(value: Any, name: str, size: int) -> int | dict:
        if not isinstance(value, int) or isinstance(value, bool) or value < 0 or value >= size:
            bounds = "no entries exist" if size == 0 else f"expected 0..{size - 1}"
            return {"ok": False, "reason": "invalid_op",
                    "hint": f"{name} {value!r} out of range ({bounds})"}
        return value

    changed = 0
    for i, op in enumerate(ops):
        op = coerce_json_or_repr(op) or {}
        if not isinstance(op, dict):
            return {"ok": False, "reason": "invalid_op",
                    "hint": f"ops[{i}] must be a dict, got {type(op).__name__}: {op!r}"}
        kind = op.get("op")
        text = op.get("text")

        if kind == "append_paragraph":
            doc.add_paragraph(op.get("text", ""))
            changed += 1
            continue

        if kind == "replace_run_text":
            para_idx = _index(op.get("paragraph_index"), "paragraph_index", len(doc.paragraphs))
            if isinstance(para_idx, dict):
                return para_idx
            para = doc.paragraphs[para_idx]
            run_idx = _index(op.get("run_index"), "run_index", len(para.runs))
            if isinstance(run_idx, dict):
                return run_idx
            if text is None:
                return {"ok": False, "reason": "invalid_op",
                        "hint": "replace_run_text needs text"}
            para.runs[run_idx].text = str(text)
            changed += 1
            continue

        if kind == "insert_paragraph_after":
            para_idx = _index(op.get("paragraph_index"), "paragraph_index", len(doc.paragraphs))
            if isinstance(para_idx, dict):
                return para_idx
            paragraph = doc.add_paragraph("" if text is None else str(text))
            doc.paragraphs[para_idx]._p.addnext(paragraph._p)
            changed += 1
            continue

        if kind == "set_table_cell":
            table_idx = _index(op.get("table_index"), "table_index", len(doc.tables))
            if isinstance(table_idx, dict):
                return table_idx
            table = doc.tables[table_idx]
            row_idx = _index(op.get("row"), "row", len(table.rows))
            if isinstance(row_idx, dict):
                return row_idx
            column_idx = _index(op.get("column"), "column", len(table.columns))
            if isinstance(column_idx, dict):
                return column_idx
            if text is None:
                return {"ok": False, "reason": "invalid_op",
                        "hint": "set_table_cell needs text"}
            table.cell(row_idx, column_idx).text = str(text)
            changed += 1
            continue

        if kind == "insert_heading":
            level = op.get("level", 1)
            if not isinstance(level, int) or isinstance(level, bool) or not 0 <= level <= 9:
                return {"ok": False, "reason": "invalid_op",
                        "hint": "insert_heading level must be an integer from 0 through 9"}
            if text is None:
                return {"ok": False, "reason": "invalid_op",
                        "hint": "insert_heading needs text"}
            after = op.get("after_paragraph_index")
            if after is not None:
                para_idx = _index(after, "after_paragraph_index", len(doc.paragraphs))
                if isinstance(para_idx, dict):
                    return para_idx
            heading = doc.add_heading(str(text), level=level)
            if after is not None:
                doc.paragraphs[para_idx]._p.addnext(heading._p)
            changed += 1
            continue

        if kind in {
            "edit_header", "edit_footer", "edit_field", "edit_drawing",
            "edit_text_box", "replace_text",
        }:
            return {
                "ok": False,
                "reason": "unsupported_op",
                "hint": f"{kind} cannot be changed losslessly with python-docx; supported "
                        "structural ops are replace_run_text, insert_paragraph_after, "
                        "set_table_cell, insert_heading, and append_paragraph",
            }

        if kind is not None:
            return {
                "ok": False,
                "reason": "invalid_op",
                "hint": f"unknown op {kind!r}; supported ops are append_paragraph, "
                        "replace_run_text, insert_paragraph_after, set_table_cell, "
                        "and insert_heading",
            }

        # Legacy operation: omitted ``op`` plus paragraph_index+text replaces the
        # entire paragraph exactly as before this richer operation set.
        idx = op.get("paragraph_index")
        if idx is None or text is None:
            return {
                "ok": False,
                "reason": "invalid_op",
                "hint": "each op needs paragraph_index + text, or op one of "
                        "append_paragraph, replace_run_text, insert_paragraph_after, "
                        "set_table_cell, insert_heading",
            }
        para_idx = _index(idx, "paragraph_index", len(doc.paragraphs))
        if isinstance(para_idx, dict):
            return para_idx
        para = doc.paragraphs[para_idx]
        if para.runs:
            para.runs[0].text = text
            for run in para.runs[1:]:
                run.text = ""
        else:
            para.add_run(text)
        changed += 1
    return changed


# --------------------------------------------------------------------------- doc (legacy, soffice bridge)

def _soffice_bin_or_err():
    """(binary, None) or (None, error-dict) — the same soffice/libreoffice discovery
    services/deliverables/engines.py uses (subprocess-only, PATH-discovered, never bundled)."""
    try:
        from services.deliverables.engines import soffice_bin  # noqa: PLC0415
    except ImportError:
        return None, {"ok": False, "reason": "engine_missing",
                       "hint": "services.deliverables engine module is unavailable"}
    binary = soffice_bin()
    if not binary:
        from services.installer.tool_setup import not_ready

        return None, {"ok": False, "reason": "converter_missing",
                      "hint": not_ready("LibreOffice", "install LibreOffice")}
    return binary, None


def _soffice_convert(binary: str, src: Path, outdir: Path, target: str) -> Path | None:
    """Convert *src* to a bare target extension through LibreOffice headless."""
    outdir.mkdir(parents=True, exist_ok=True)
    try:
        proc = subprocess.run(
            [binary, "--headless", "--convert-to", target, "--outdir", str(outdir), str(src)],
            capture_output=True,
            encoding="utf-8", errors="replace",
            timeout=120,
            env=outside_env(),
        )
    except (OSError, subprocess.SubprocessError):
        return None
    out = outdir / f"{src.stem}.{target}"
    if proc.returncode != 0 or not out.is_file():
        return None
    return out


def _extract_doc(path: str) -> dict:
    binary, err = _soffice_bin_or_err()
    if err:
        return err
    with tempfile.TemporaryDirectory() as tmp:
        converted = _soffice_convert(binary, Path(path), Path(tmp), "docx")
        if converted is None:
            return {"ok": False, "reason": "converter_missing",
                     "hint": f"libreoffice could not convert {Path(path).name} to docx"}
        result = _extract_docx(str(converted))
    if result.get("ok"):
        result = dict(result)
        result["kind"] = "doc"
    return result


_CONVERTED_EXTRACT_TARGETS = {
    "odt": "docx",
    "odp": "pptx",
    "ods": "xlsx",
    "ppt": "pptx",
    "xls": "xlsx",
}
_CONVERT_KINDS = frozenset({
    "docx", "odt", "pdf", "pptx", "odp", "xlsx", "ods", "csv", "html", "txt",
})


def _extract_converted(path: str, kind: str, target: str) -> dict:
    binary, err = _soffice_bin_or_err()
    if err:
        return err
    with tempfile.TemporaryDirectory() as tmp:
        converted = _soffice_convert(binary, Path(path), Path(tmp), target)
        if converted is None:
            return {
                "ok": False,
                "reason": "conversion_failed",
                "hint": f"LibreOffice could not convert {Path(path).name} to {target}",
            }
        if target == "docx":
            result = _extract_docx(str(converted))
        elif target == "pptx":
            result = _extract_pptx(str(converted))
        else:
            result = _extract_xlsx(str(converted), keep_vba=False)
    if result.get("ok"):
        result = dict(result)
        result["kind"] = kind
    return result


def _convert_office_file(path: str, target: str, out: str = "") -> dict:
    src = Path(path)
    source_kind = src.suffix.lower().lstrip(".")
    target = target.lower().lstrip(".")
    if source_kind not in _CONVERT_KINDS:
        return {
            "ok": False,
            "reason": "unsupported_kind",
            "hint": f"source '.{source_kind}' is unsupported; supported: "
                    f"{', '.join(sorted(_CONVERT_KINDS))}",
        }
    if target not in _CONVERT_KINDS:
        return {
            "ok": False,
            "reason": "unsupported_kind",
            "hint": f"target '.{target}' is unsupported; supported: "
                    f"{', '.join(sorted(_CONVERT_KINDS))}",
        }
    if not src.is_file():
        return {"ok": False, "reason": "not_found", "hint": f"no file at {src}"}
    dest = Path(out) if out else src.with_suffix(f".{target}")
    if dest.suffix.lower() != f".{target}":
        return {
            "ok": False,
            "reason": "invalid_output",
            "hint": f"out must end in '.{target}' so its format is not misrepresented",
        }
    binary, err = _soffice_bin_or_err()
    if err:
        return err
    with tempfile.TemporaryDirectory() as tmp:
        converted = _soffice_convert(binary, src, Path(tmp), target)
        if converted is None:
            return {
                "ok": False,
                "reason": "conversion_failed",
                "hint": f"LibreOffice could not convert {src.name} to {target}",
            }
        try:
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(converted, dest)
        except OSError as exc:
            return {"ok": False, "reason": "write_failed", "hint": str(exc)}
    return {"ok": True, "path": str(dest), "kind": target, "source_kind": source_kind}


# --------------------------------------------------------------------------- frozen shared extraction

_OXIDE_KINDS = frozenset({"docx", "doc", "pptx", "ppt", "xlsx", "xls", "xlsm"})


def _extract_via_office_oxide(path: str, kind: str) -> dict | None:
    """Prefer office_oxide (https://github.com/yfedoseev/office_oxide) for text extract.

    Returns a contract-shaped dict on success, or None to fall through to the
    python-docx/openpyxl/python-pptx path (missing wheel, unsupported kind, or
    extract failure). Spreadsheet ``sheets`` structured payload is left to the
    openpyxl path — oxide only supplies flattened ``text`` / markdown here.
    """
    if kind not in _OXIDE_KINDS:
        return None
    try:
        from office_oxide import Document, extract_text, to_markdown  # noqa: PLC0415
    except ImportError:
        return None
    try:
        text = ""
        # Prefer markdown when available (tables read better for the agent).
        try:
            text = to_markdown(path) or ""
        except Exception:  # noqa: BLE001
            text = ""
        if not text.strip():
            try:
                text = extract_text(path) or ""
            except Exception:  # noqa: BLE001
                text = ""
        if not text.strip():
            with Document.open(path) as doc:
                text = (doc.to_markdown() if hasattr(doc, "to_markdown") else "") or ""
                if not text.strip():
                    text = (doc.plain_text() if hasattr(doc, "plain_text") else "") or ""
        if not text.strip():
            return None
        # Map legacy ppt/xls kinds onto the contract vocabulary the host expects.
        out_kind = kind
        if kind == "ppt":
            out_kind = "pptx"
        elif kind == "xls":
            out_kind = "xlsx"
        return {"ok": True, "kind": out_kind, "text": text, "engine": "office_oxide"}
    except Exception:  # noqa: BLE001 — never raise out of extract_office
        return None


def extract_office(path: str) -> dict:
    """Extract text/structure by extension for MCP and the shared worker RPC.

    Native readers handle pptx/xlsx/xlsm/csv/pdf/docx. LibreOffice converts
    odt→docx, odp→pptx, ods→xlsx, ppt→pptx, xls→xlsx before those same readers run;
    legacy doc keeps its existing doc→docx path. The source extension is returned as
    ``kind`` and spreadsheet sources include ``sheets``.
    """
    kind = _kind_for(path)
    if kind in _CONVERTED_EXTRACT_TARGETS:
        return _extract_converted(path, kind, _CONVERTED_EXTRACT_TARGETS[kind])

    oxide = _extract_via_office_oxide(path, kind)
    # Spreadsheets still need the structured sheets payload for the host docs panel.
    if oxide is not None and kind not in ("xlsx", "xlsm"):
        return oxide
    if kind == "pptx":
        return _extract_pptx(path)
    if kind in ("xlsx", "xlsm"):
        result = _extract_xlsx(path, keep_vba=(kind == "xlsm"))
        if result.get("ok") and oxide is not None and oxide.get("text"):
            result = dict(result)
            result["text"] = oxide["text"]
            result["engine"] = "office_oxide+openpyxl"
        return result
    if kind == "csv":
        return _extract_csv(path)
    if kind == "pdf":
        return _extract_pdf(path)
    if kind == "doc":
        return _extract_doc(path)
    if kind == "docx":
        return _extract_docx(path)
    return {
        "ok": False,
        "reason": "unsupported_kind",
        "hint": f"office_extract does not support '.{kind}' — supported: "
                "pptx, ppt, odp, xlsx, xlsm, xls, ods, csv, pdf, docx, doc, odt",
    }


# --------------------------------------------------------------------------- registration

def register_office_tools(mcp) -> None:
    """Register the office_* tool family onto *mcp* (contracts/office.md)."""

    @mcp.tool()
    def office_extract(path: str) -> str:
        """Extract pptx/ppt/odp, xlsx/xlsm/xls/ods, csv, pdf, docx/doc, or odt.

        OpenDocument and legacy ppt/xls inputs require LibreOffice and return
        ``reason:"converter_missing"`` with an install hint when it is unavailable.
        Spreadsheet results include ``sheets:[{name, rows:[[...]]}]``. This is also the
        frozen ``office_extract`` worker RPC used by the host documents panel.
        """
        path, refused = _admit(path, text=_kind_for(path) in _TEXT_KINDS)
        if refused:
            return refused
        return _to_envelope(extract_office(path))

    @mcp.tool()
    def office_convert(path: str, to: str, out: str = "") -> str:
        """Convert between docx, odt, pdf, pptx, odp, xlsx, ods, csv, html, and txt.

        LibreOffice runs headlessly as an external converter. By default the result is
        written beside *path* with the target suffix; pass *out* for an explicit output
        path. Returns ``{ok,path,kind,source_kind}``.
        """
        path, refused = _admit(path)
        if not refused and out:
            out, refused = _admit(out, write=True)
        elif not refused:
            refused = _admit(str(Path(path).with_suffix('.' + str(to).lower().lstrip('.'))), write=True)[1]
        if refused:
            return refused
        return _to_envelope(_convert_office_file(path, to, out))

    @mcp.tool()
    def office_read_pptx(path: str) -> str:
        """Structured slide read. Returns ``{ok, slides:[{index, title, text_runs, notes}]}``."""
        path, refused = _admit(path)
        if refused:
            return refused
        try:
            Presentation = _pptx_module()
        except ImportError:
            return _err("engine_missing", "python-pptx is not installed")
        try:
            prs = Presentation(path)
        except Exception as exc:  # noqa: BLE001
            return _err("open_failed", str(exc))
        slides = []
        for i, slide in enumerate(prs.slides):
            title = slide.shapes.title.text if slide.shapes.title is not None else ""
            text_runs = [shape.text_frame.text for shape in slide.shapes
                         if shape.has_text_frame and shape.text_frame.text.strip()]
            notes = slide.notes_slide.notes_text_frame.text if slide.has_notes_slide else ""
            slides.append({"index": i, "title": title, "text_runs": text_runs, "notes": notes})
        return _ok(slides=slides)

    @mcp.tool()
    def office_edit_pptx(path: str, ops: list[dict], out_path: str = "") -> str:
        """Edit text frames or table cells without changing slide layout.

        Text op: ``{slide, shape_index, text}``. Table op adds zero-based ``row`` and
        ``column``. Saves over *path* or to *out_path* and returns
        ``{ok,path,slides_changed}``.
        """
        path, out_path, refused = _admit_edit(path, out_path)
        if refused:
            return refused
        try:
            Presentation = _pptx_module()
        except ImportError:
            return _err("engine_missing", "python-pptx is not installed")
        try:
            prs = Presentation(path)
        except Exception as exc:  # noqa: BLE001
            return _err("open_failed", str(exc))
        # Stringified ops used to iterate as raw characters and crash on `op.get(...)`
        # with a bare AttributeError — coerce first, same defect as _apply_docx_ops.
        try:
            ops = require_list(ops, "ops",
                                'a list of pptx ops, e.g. '
                                '[{"slide":0,"shape_index":1,"text":"..."}]') if ops else []
        except ValueError as exc:
            return _err("invalid_op", str(exc))
        changed = 0
        for i, op in enumerate(ops):
            op = coerce_json_or_repr(op) or {}
            if not isinstance(op, dict):
                return _err("invalid_op", f"ops[{i}] must be a dict, got "
                            f"{type(op).__name__}: {op!r}")
            si, shi, text = op.get("slide"), op.get("shape_index"), op.get("text")
            if si is None or shi is None or text is None:
                return _err("invalid_op", "each op needs slide, shape_index, text")
            if si < 0 or si >= len(prs.slides):
                return _err("invalid_op", f"slide {si} out of range")
            shapes = list(prs.slides[si].shapes)
            if shi < 0 or shi >= len(shapes):
                return _err("invalid_op", f"shape_index {shi} out of range on slide {si}")
            shape = shapes[shi]
            row, column = op.get("row"), op.get("column")
            if row is not None or column is not None:
                if row is None or column is None:
                    return _err("invalid_op", "table edits need both row and column")
                if not shape.has_table:
                    return _err("invalid_op", f"shape {shi} on slide {si} has no table")
                table = shape.table
                if (not isinstance(row, int) or isinstance(row, bool)
                        or row < 0 or row >= len(table.rows)):
                    return _err("invalid_op", f"row {row!r} out of range")
                if (not isinstance(column, int) or isinstance(column, bool)
                        or column < 0 or column >= len(table.columns)):
                    return _err("invalid_op", f"column {column!r} out of range")
                table.cell(row, column).text = text
            else:
                if not shape.has_text_frame:
                    return _err("invalid_op", f"shape {shi} on slide {si} has no text frame")
                shape.text_frame.text = text
            changed += 1
        dest = out_path or path
        try:
            prs.save(dest)
        except Exception as exc:  # noqa: BLE001
            return _err("save_failed", str(exc))
        return _ok(path=dest, slides_changed=changed)

    @mcp.tool()
    def office_read_xlsx(path: str, sheet: str = "") -> str:
        """Returns ``{ok, sheets:[{name, rows}]}``, or a single sheet if *sheet* is given.
        ``keep_vba`` is auto-detected from a ``.xlsm`` extension."""
        path, refused = _admit(path)
        if refused:
            return refused
        try:
            openpyxl = _openpyxl_module()
        except ImportError:
            return _err("engine_missing", "openpyxl is not installed")
        keep_vba = Path(path).suffix.lower() == ".xlsm"
        try:
            wb = openpyxl.load_workbook(path, data_only=True, keep_vba=keep_vba)
        except Exception as exc:  # noqa: BLE001
            return _err("open_failed", str(exc))
        if sheet:
            if sheet not in wb.sheetnames:
                return _err("invalid_sheet", f"no sheet named '{sheet}'")
            ws = wb[sheet]
            rows = [[_jsonable_cell(v) for v in row] for row in ws.iter_rows(values_only=True)]
            return _ok(sheets=[{"name": ws.title, "rows": rows}])
        sheets = [{"name": ws.title,
                   "rows": [[_jsonable_cell(v) for v in row] for row in ws.iter_rows(values_only=True)]}
                  for ws in wb.worksheets]
        return _ok(sheets=sheets)

    @mcp.tool()
    def office_edit_xlsx(path: str, sheet: str, cells: dict[str, Any], out_path: str = "") -> str:
        """``cells``: ``{"B2": 214.8, "C3": "=SUM(B2:B5)"}`` — preserves other formulas
        (opened with ``data_only=False``). ``.xlsm`` auto keep_vba=True; the macro *code*
        stays an opaque blob (only cell/sheet data is editable). Returns
        ``{ok, path, cells_changed}``."""
        path, out_path, refused = _admit_edit(path, out_path)
        if refused:
            return refused
        try:
            openpyxl = _openpyxl_module()
        except ImportError:
            return _err("engine_missing", "openpyxl is not installed")
        keep_vba = Path(path).suffix.lower() == ".xlsm"
        try:
            wb = openpyxl.load_workbook(path, data_only=False, keep_vba=keep_vba)
        except Exception as exc:  # noqa: BLE001
            return _err("open_failed", str(exc))
        if sheet not in wb.sheetnames:
            return _err("invalid_sheet", f"no sheet named '{sheet}'")
        ws = wb[sheet]
        # `(cells or {}).items()` used to crash with a bare AttributeError when cells
        # arrived stringified — coerce so a well-formed dict that just arrived as text
        # keeps working instead of dying on `'str' object has no attribute 'items'`.
        try:
            cells = require_mapping(cells, "cells",
                                     'a dict of cell address -> value, e.g. '
                                     '{"B2": 214.8, "C3": "=SUM(B2:B5)"}') if cells else {}
        except ValueError as exc:
            return _err("invalid_op", str(exc))
        for addr, value in cells.items():
            try:
                ws[addr] = value
            except Exception as exc:  # noqa: BLE001
                return _err("invalid_cell", f"{addr}: {exc}")
        dest = out_path or path
        try:
            wb.save(dest)
        except Exception as exc:  # noqa: BLE001
            return _err("save_failed", str(exc))
        fields = {"path": dest, "cells_changed": len(cells or {})}
        if keep_vba:
            fields["hint"] = "macro code in .xlsm is preserved as an opaque blob — only cell/sheet data was edited"
        return _ok(**fields)

    @mcp.tool()
    def office_read_csv(path: str, limit: int = 0) -> str:
        """Returns ``{ok, header, rows}`` (``rows`` capped to *limit* when > 0)."""
        path, refused = _admit(path, text=True)
        if refused:
            return refused
        try:
            with open(path, newline="", encoding="utf-8") as f:
                rows = list(csv.reader(f))
        except Exception as exc:  # noqa: BLE001
            return _err("open_failed", str(exc))
        header = rows[0] if rows else []
        data_rows = rows[1:] if rows else []
        if limit and limit > 0:
            data_rows = data_rows[:limit]
        return _ok(header=header, rows=data_rows)

    @mcp.tool()
    def office_edit_csv(path: str, rows: list[list], header: list[str] | None = None,
                        out_path: str = "") -> str:
        """Full-file rewrite (csv has no partial-edit primitive). Returns
        ``{ok, path, row_count}``."""
        path, out_path, refused = _admit_edit(path, out_path, text=True)
        if refused:
            return refused
        dest = out_path or path
        # A stringified rows/header batch used to writerow() its own CHARACTERS as
        # columns — worse than a crash, it wrote a syntactically valid but garbage CSV
        # while reporting success. Coerce and require each row to be a real list.
        try:
            if header:
                header = require_list(header, "header",
                                       'a list of column names, e.g. ["id","name"]')
            rows = require_list(rows, "rows",
                                 'a list of rows, each a list of cell values, e.g. '
                                 '[["a","b"],["c","d"]]') if rows else []
        except ValueError as exc:
            return _err("invalid_op", str(exc))
        coerced_rows = []
        for i, row in enumerate(rows):
            row = coerce_json_or_repr(row)
            if not isinstance(row, list):
                return _err("invalid_op",
                            f"rows[{i}] must be a list of cell values, got "
                            f"{type(row).__name__}: {row!r}")
            coerced_rows.append(row)
        rows = coerced_rows
        try:
            with open(dest, "w", newline="", encoding="utf-8") as f:
                writer = csv.writer(f)
                if header:
                    writer.writerow(header)
                for row in rows:
                    writer.writerow(row)
        except Exception as exc:  # noqa: BLE001
            return _err("write_failed", str(exc))
        return _ok(path=dest, row_count=len(rows or []))

    @mcp.tool()
    def office_read_pdf(path: str, page_range: str = "") -> str:
        """pypdfium2 text extraction. ``page_range`` is 1-based ("1-3,5"; empty = all pages).
        Returns ``{ok, pages:[{index, text}], page_count}`` (``index`` is 0-based)."""
        path, refused = _admit(path)
        if refused:
            return refused
        try:
            import pypdfium2 as pdfium  # noqa: PLC0415
        except ImportError:
            return _err("engine_missing", "pypdfium2 is not installed")
        try:
            doc = pdfium.PdfDocument(str(path))
        except Exception as exc:  # noqa: BLE001
            return _to_envelope(_pdf_error(exc))
        try:
            count = len(doc)
            idxs = _parse_page_range(page_range, count)
            pages = [{"index": i, "text": doc[i].get_textpage().get_text_range()} for i in idxs]
        finally:
            doc.close()
        return _ok(pages=pages, page_count=count)

    @mcp.tool()
    def office_edit_pdf(path: str, ops: list[dict], out_path: str = "") -> str:
        """pypdf PAGE-LEVEL ops only — ``{"op":"rotate","page":0,"degrees":90}``,
        ``{"op":"delete","page":2}``, ``{"op":"merge","with_path":"other.pdf"}``,
        ``{"op":"set_metadata","title":...}``. NOT text/content editing — anything requiring
        reflow returns ``reason:"unsupported_op"``. Returns ``{ok, path, pages}``."""
        path, out_path, refused = _admit_edit(path, out_path)
        if refused:
            return refused
        try:
            import pypdf  # noqa: PLC0415
        except ImportError:
            return _err("engine_missing", "pypdf is not installed")
        writer = pypdf.PdfWriter()

        def add_pages(source: str) -> str | None:
            try:
                for page in pypdf.PdfReader(source).pages:
                    writer.add_page(page)
            except Exception as exc:  # noqa: BLE001
                return _err("open_failed", str(exc))
            return None

        refused = add_pages(path)
        if refused:
            return refused
        # Same stringified-ops crash class fixed in office_edit_pptx/_apply_docx_ops.
        try:
            ops = require_list(ops, "ops",
                                'a list of pdf ops, e.g. [{"op":"rotate","page":0,'
                                '"degrees":90}]') if ops else []
        except ValueError as exc:
            return _err("invalid_op", str(exc))
        for i, op in enumerate(ops):
            op = coerce_json_or_repr(op) or {}
            if not isinstance(op, dict):
                return _err("invalid_op", f"ops[{i}] must be a dict, got "
                            f"{type(op).__name__}: {op!r}")
            kind = op.get("op")
            if kind == "rotate":
                idx = op.get("page")
                if idx is None or idx < 0 or idx >= len(writer.pages):
                    return _err("invalid_op", f"rotate: page {idx} out of range")
                writer.pages[idx].rotate(op.get("degrees", 90))
            elif kind == "delete":
                idx = op.get("page")
                if idx is None or idx < 0 or idx >= len(writer.pages):
                    return _err("invalid_op", f"delete: page {idx} out of range")
                writer.remove_page(idx)
            elif kind == "merge":
                with_path = op.get("with_path")
                if not with_path:
                    return _err("invalid_op", "merge: with_path required")
                with_path, refused = _admit(with_path)
                refused = refused or add_pages(with_path)
                if refused:
                    return refused
            elif kind == "set_metadata":
                writer.add_metadata({f"/{k.capitalize()}": v for k, v in op.items() if k != "op"})
            elif kind in ("edit_text", "replace_text", "reflow"):
                return _err("unsupported_op",
                            "PDF text content cannot be edited directly — extract to docx, "
                            "edit, then re-export to PDF via render_document")
            else:
                # class-3 CONTENTLESS ERROR: this used to name neither the offending
                # value nor the accepted vocabulary — "unknown op 'x'" and nothing
                # else. The vocabulary here is closed and small; say it.
                return _err("invalid_op",
                            f"unknown op '{kind}'. PDF ops: rotate, delete, merge, "
                            f"set_metadata (page-level only — edit_text/replace_text/"
                            f"reflow are recognized but unsupported, see reason "
                            f"'unsupported_op' above)")
        dest = out_path or path
        try:
            with open(dest, "wb") as f:
                writer.write(f)
        except Exception as exc:  # noqa: BLE001
            return _err("save_failed", str(exc))
        return _ok(path=dest, pages=len(writer.pages))

    @mcp.tool()
    def office_read_docx(path: str) -> str:
        """Read a .docx file at *path*; returns ``{ok, paragraphs, tables}``."""
        path, refused = _admit(path)
        if refused:
            return refused
        return _to_envelope(_read_docx_structured(path))

    @mcp.tool()
    def office_edit_docx(path: str, ops: list[dict], out_path: str = "") -> str:
        """Apply lossless body-level edits while preserving non-target content and formatting.

        Operations: legacy whole-paragraph ``{paragraph_index,text}``,
        ``append_paragraph``, ``replace_run_text`` (paragraph_index/run_index/text),
        ``insert_paragraph_after`` (paragraph_index/text), ``set_table_cell``
        (table_index/row/column/text), and ``insert_heading`` (text/level, optional
        after_paragraph_index). Returns ``{ok,path,paragraphs_changed}``.
        """
        path, out_path, refused = _admit_edit(path, out_path)
        if refused:
            return refused
        try:
            docx = _docx_module()
        except ImportError:
            return _err("engine_missing", "python-docx is not installed")
        try:
            doc = docx.Document(path)
        except Exception as exc:  # noqa: BLE001
            return _err("open_failed", str(exc))
        try:
            changed = _apply_docx_ops(doc, ops)
        except Exception as exc:  # noqa: BLE001
            return _err(
                "unsupported_op",
                f"python-docx could not apply the requested edit without risking "
                f"non-target content: {exc}",
            )
        if isinstance(changed, dict):
            return _to_envelope(changed)
        dest = out_path or path
        try:
            doc.save(dest)
        except Exception as exc:  # noqa: BLE001
            return _err("save_failed", str(exc))
        return _ok(path=dest, paragraphs_changed=changed)

    @mcp.tool()
    def office_read_doc(path: str) -> str:
        """Legacy .doc: ``soffice --headless --convert-to docx`` to a tmp dir, then read the
        result the same way ``office_read_docx`` does. ``reason:"converter_missing"`` if
        soffice/libreoffice is absent from PATH. Returns ``{ok, paragraphs, tables}``."""
        path, refused = _admit(path)
        if refused:
            return refused
        binary, err = _soffice_bin_or_err()
        if err:
            return _to_envelope(err)
        with tempfile.TemporaryDirectory() as tmp:
            converted = _soffice_convert(binary, Path(path), Path(tmp), "docx")
            if converted is None:
                return _err("converter_missing", f"libreoffice could not convert {Path(path).name} to docx")
            return _to_envelope(_read_docx_structured(str(converted)))

    @mcp.tool()
    def office_edit_doc(path: str, ops: list[dict], out_path: str = "") -> str:
        """Lossy round-trip: soffice .doc→.docx, apply ``office_edit_docx``-style *ops*,
        soffice .docx→.doc back over *out_path* (default: the original *path*). Legacy
        .doc-only features may not survive an OOXML round-trip — this is inherent to the
        format. ``reason:"converter_missing"`` if soffice/libreoffice is absent from PATH.
        Returns ``{ok, path, paragraphs_changed, hint}``."""
        path, out_path, refused = _admit_edit(path, out_path)
        if refused:
            return refused
        binary, err = _soffice_bin_or_err()
        if err:
            return _to_envelope(err)
        try:
            docx = _docx_module()
        except ImportError:
            return _err("engine_missing", "python-docx is not installed")
        with tempfile.TemporaryDirectory() as tmp:
            outdir = Path(tmp)
            converted = _soffice_convert(binary, Path(path), outdir, "docx")
            if converted is None:
                return _err("converter_missing", f"libreoffice could not convert {Path(path).name} to docx")
            try:
                doc = docx.Document(str(converted))
            except Exception as exc:  # noqa: BLE001
                return _err("open_failed", str(exc))
            changed = _apply_docx_ops(doc, ops)
            if isinstance(changed, dict):
                return _to_envelope(changed)
            try:
                doc.save(str(converted))
            except Exception as exc:  # noqa: BLE001
                return _err("save_failed", str(exc))
            back = _soffice_convert(binary, converted, outdir, "doc")
            if back is None:
                return _err("converter_missing", "libreoffice could not convert back to .doc")
            dest = Path(out_path or path)
            dest.write_bytes(back.read_bytes())
        return _ok(path=str(dest), paragraphs_changed=changed,
                   hint="lossy round-trip through LibreOffice — legacy .doc-only features may not survive")
