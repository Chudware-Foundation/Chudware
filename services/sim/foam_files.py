"""How the files of an OpenFOAM case are written. Standard library only."""

from __future__ import annotations

from pathlib import Path


def _header(cls: str, obj: str, loc: str = "") -> str:
    locline = f'    location    "{loc}";\n' if loc else ""
    return (
        "/*--------------------------------*- C++ -*----------------------------------*\\\n"
        "| Chudware OpenFOAM bridge - generated case                                     |\n"
        "\\*---------------------------------------------------------------------------*/\n"
        "FoamFile\n{\n    version     2.0;\n    format      ascii;\n"
        f"    class       {cls};\n{locline}    object      {obj};\n}}\n"
        "// * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * //\n\n"
    )


def _w(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="ascii", newline="\n")
