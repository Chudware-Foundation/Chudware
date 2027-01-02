"""Vendors as they write themselves, and the vendors a search names."""
from __future__ import annotations

import re
from functools import lru_cache

# An adapter's own ``label`` wins over this map.
SITE_LABELS: dict[str, str] = {
    "mcmaster":         "McMaster-Carr",
    "grabcad":          "GrabCAD",
    "traceparts":       "TraceParts",
    "amazon":           "Amazon Business",
    "jlcpcb":           "JLCPCB",
    "pcbway":           "PCBWay",
    "misumi":           "MISUMI",
    "lcsc":             "LCSC",
    "digikey":          "DigiKey",
    "snapeda":          "SnapEDA",
    "content3d":        "3D ContentCentral",
    "3dcontentcentral": "3D ContentCentral",
    "homedepot":        "Home Depot",
    "lowes":            "Lowe's",
    "acehardware":      "Ace Hardware",
    "grainger":         "Grainger",
    "fastenal":         "Fastenal",
    "harborfreight":    "Harbor Freight",
    "tractorsupply":    "Tractor Supply",
    "onlinemetals":     "OnlineMetals",
    "metalsdepot":      "Metals Depot",
    "printables":       "Printables",
    "makerworld":       "MakerWorld",
    "8020":             "80/20",
    "acpcomposites":    "ACP Composites",
    "anaheimautomation": "Anaheim Automation",
    "applerubber":      "Apple Rubber",
    "baileyhydraulics": "Bailey Hydraulics",
    "batteryspace":     "BatterySpace",
    "boschrexroth":     "Bosch Rexroth",
    "cadenas":          "3Dfindit (CADENAS)",
    "componentsearchengine": "Component Search Engine",
    "coremarkmetals":   "Coremark Metals",
    "cui":              "Same Sky (CUI)",
    "datasheet4u":      "Datasheet4U",
    "dfrobot":          "DFRobot",
    "fibreglast":       "Fibre Glast",
    "freecadlibrary":   "FreeCAD Library",
    "futureelectronics": "Future Electronics",
    "gbstandards":      "GB Standards",
    "globaloring":      "Global O-Ring",
    "hdsc":             "HDSC",
    "hiwin":            "HIWIN",
    "hydraforce":       "HydraForce",
    "igus":             "igus",
    "marcorubber":      "Marco Rubber",
    "maxon":            "maxon",
    "meanwell":         "MEAN WELL",
    "orientalmotor":    "Oriental Motor",
    "professionalplastics": "Professional Plastics",
    "rockwest":         "Rock West Composites",
    "seeedstudio":      "Seeed Studio",
    "servocity":        "ServoCity",
    "speedymetals":     "Speedy Metals",
    "surpluscenter":    "Surplus Center",
    "thk":              "THK",
    "ultralibrarian":   "Ultra Librarian",
    "wch":              "WCH",
}

# What people type instead. "8020" alone is also a fan size.
_ALSO_WRITTEN = {"boschrexroth": ("rexroth",)}


@lru_cache(maxsize=None)
def _pattern(site: str) -> re.Pattern:
    if site == "8020":
        return re.compile(r"(?<![\w/])80/20(?![\w/])")
    label = re.sub(r"\(.*?\)", "", SITE_LABELS.get(site, site))
    spellings = [r"[\W_]*".join(re.findall(r"[a-z0-9]+", name.casefold()))
                 for name in (label, site, *_ALSO_WRITTEN.get(site, ()))]
    return re.compile(rf"(?:\b(?:from|at|by)\s+)?(?<![a-z0-9])(?:{'|'.join(spellings)})(?:'s)?(?![a-z0-9])", re.I)


def without_vendor(query: str, site: str) -> str:
    """``query`` without the vendor's own name: its search would look for that word in every part."""
    if "://" in query:
        return query
    return " ".join(_pattern(site).sub(" ", query).split()) or query


def named_vendors(query: str) -> list[str]:
    """The vendors that ``query`` names next to what it looks for, in its order."""
    from services.browser.adapters import all_adapters
    found = sorted((match.start(), adapter.key) for adapter in all_adapters()
                   if (match := _pattern(adapter.key).search(query)))
    return [site for _, site in found if without_vendor(query, site) != query]
