#!/usr/bin/env python3
"""Write the parts list (CycloneDX 1.6 SBOM) of a finished Windows or Linux package.

    generate_sbom.py --payload DIR --platform windows-x86_64|linux-x86_64 --version X.Y.Z --out FILE
    generate_sbom.py --check

--payload is the finished payload: the folder the installers pack, or the extracted AppImage.
What it holds decides what is listed:

* Python packages, from their own metadata in the bundled runtime, and that runtime;
* native code, from packaging/native_components.json, with the files that belong to it;
* on Linux the distribution's libraries, from licenses/SOURCES.txt (collect_licenses.py);
* on Windows the Visual C++ runtime.

The helper programs setup downloads (services/installer/tools.lock.json) and the Copilot
runtime are not in the package. They are listed with scope "optional" and the property
chudware:delivery = "installed by setup".

A library that belongs to nothing in the list is still listed, by file name and hash, and
reported, so the list is never silently short of one. --check, part of scripts/check.py,
compares native_components.json with what the native build downloads.
"""
from __future__ import annotations

import argparse
import datetime
import email.parser
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import uuid
from fnmatch import fnmatchcase
from pathlib import Path
from urllib.parse import quote, urlsplit

REPO = Path(__file__).resolve().parents[1]
NATIVE = REPO / "packaging" / "native_components.json"
PYTHON_LOCK = REPO / "packaging" / "python-runtime.lock.json"
TOOLS_LOCK = REPO / "services" / "installer" / "tools.lock.json"
PLATFORMS = ("windows-x86_64", "linux-x86_64")
RUNTIME = {"windows-x86_64": "sidecars/python/", "linux-x86_64": "usr/lib/chudware-python/"}
MSVC = ("concrt140.dll", "msvcp140*.dll", "vccorlib140.dll", "vcomp140.dll", "vcruntime140*.dll",
        "sidecars/vcruntime140*.dll")
# Where the native build names what it downloads.
BUILD_FILES = ("core/CMakeLists.txt", "core/cmake/*.cmake", "host/CMakeLists.txt", "host/cmake/*.cmake",
               "scripts/fetch_cef_posix.sh", "scripts/fetch_cef_windows.ps1")
CPYTHON = ("sidecars/python3*.dll", "sidecars/python/DLLs/*", "usr/lib/chudware-python/lib/libpython3*")
OWN = ("chudware*.exe", "chudware*.dll", "libchudware*.dll", "sidecars/chudware-*.exe")


def matches(path: str, patterns: tuple[str, ...] | list[str]) -> bool:
    return any(fnmatchcase(path, pattern) for pattern in patterns)


def file_version(path: Path) -> str:
    """The FileVersion of a Windows program or DLL, read from its version resource."""
    data = path.read_bytes()
    at = data.index(b"\xbd\x04\xef\xfe")  # VS_FIXEDFILEINFO
    high, low = struct.unpack_from("<II", data, at + 8)
    return f"{high >> 16}.{high & 0xFFFF}.{low >> 16}.{low & 0xFFFF}"


def generic_purl(name: str, version: str, url: str = "", sha256: str = "") -> str:
    slug = re.sub(r"[^a-z0-9.+-]+", "-", name.lower()).strip("-")
    query = [f"checksum=sha256:{sha256}"] * bool(sha256) + [f"download_url={quote(url, safe='')}"] * bool(url)
    return f"pkg:generic/{slug}@{quote(version, safe='')}" + ("?" + "&".join(query) if query else "")


def component(name: str, version: str = "", *, license: str = "", purl: str = "", url: str = "",
              delivery: str = "bundled", kind: str = "library", **more: object) -> dict:
    item: dict = {"type": kind, "bom-ref": purl.partition("?")[0] or name, "name": name}
    if version:
        item["version"] = version
    item["scope"] = "optional" if delivery == "installed by setup" else "required"
    if license:
        item["licenses"] = [{"expression": license}]
    if purl:
        item["purl"] = purl
    if url:
        item["externalReferences"] = [{"type": "website", "url": url}]
    item["properties"] = [{"name": "chudware:delivery", "value": delivery}]
    item.update({key: value for key, value in more.items() if value})
    return item


def files(manifest: dict[str, str], patterns: tuple[str, ...] | list[str]) -> list[dict]:
    return [{"type": "file", "bom-ref": f"file:{path}", "name": path,
             "hashes": [{"alg": "SHA-256", "content": manifest[path]}]}
            for path in sorted(manifest) if matches(path, patterns)]


def native(platform: str, manifest: dict[str, str]) -> tuple[list[dict], list[tuple[str, str]]]:
    """The components of native_components.json, and which of them carries which other."""
    items, edges, refs = [], [], {"CPython": "CPython"}
    for entry in json.loads(NATIVE.read_text(encoding="utf-8"))["components"]:
        if platform not in entry.get("platforms", PLATFORMS):
            continue
        name, version = entry["name"], entry.get("version", "")
        pins = entry.get("pins", "")
        pin = pins if isinstance(pins, str) else pins[platform]
        if "inside" in entry:
            pin = ""  # the pin is that of the archive around it
        repository = urlsplit(entry["url"])
        if len(pin) == 40 and repository.netloc == "github.com":
            purl = f"pkg:github{repository.path.lower()}@{pin}"
        else:
            purl = generic_purl(name, version, sha256=pin if len(pin) == 64 else "") if version else ""
        item = component(name, version, license=entry["license"], purl=purl, url=entry["url"],
                         cpe=entry.get("cpe"), description=entry.get("description"),
                         components=files(manifest, entry.get("files", [])))
        items.append(item)
        refs[name] = item["bom-ref"]
        if "inside" in entry:
            edges.append((entry["inside"], item["bom-ref"]))
    return items, [(refs[outer], inner) for outer, inner in edges]


def python_license(metadata: email.message.Message) -> list[dict]:
    if metadata["License-Expression"]:
        return [{"expression": metadata["License-Expression"]}]
    names = [line.rsplit(" :: ", 1)[-1] for line in metadata.get_all("Classifier", [])
             if line.startswith("License :: ") and line != "License :: OSI Approved"]
    text = (metadata["License"] or "").strip()
    if not names and text and "\n" not in text and len(text) < 80:
        names = [text]
    return [{"license": {"name": name}} for name in names]


def python_packages(payload: Path, platform: str, manifest: dict[str, str]) -> tuple[list[dict], list[tuple[str, str]]]:
    found = {}
    for path in manifest:
        # Only what is installed: some packages carry the metadata of code they copied in.
        if path.startswith(RUNTIME[platform]) and re.search(r"/site-packages/[^/]+\.dist-info/METADATA$", path):
            metadata = email.parser.HeaderParser().parsestr((payload / path).read_text(encoding="utf-8"))
            found[re.sub(r"[-_.]+", "-", metadata["Name"]).lower()] = metadata
    if not found:
        raise SystemExit(f"error: no Python packages under {payload / RUNTIME[platform]}")
    items, edges = [], []
    for name, metadata in sorted(found.items()):
        purl = f"pkg:pypi/{name}@{metadata['Version']}"
        item = component(metadata["Name"], metadata["Version"], purl=purl)
        if licenses := python_license(metadata):
            item["licenses"] = licenses
        items.append(item)
        for requirement in metadata.get_all("Requires-Dist", []):
            needed = re.sub(r"[-_.]+", "-", re.match(r"[\w.-]+", requirement)[0]).lower()
            if needed in found and "extra ==" not in requirement:
                edges.append((item["bom-ref"], f"pkg:pypi/{needed}@{found[needed]['Version']}"))
    return items, edges


def system_packages(payload: Path) -> list[dict]:
    """The distribution packages whose libraries the Linux package carries, by source package."""
    licenses = {}
    if shutil.which("rpm"):
        listing = subprocess.run(["rpm", "-qa", "--qf", "%{SOURCERPM}\t%{LICENSE}\n"],
                                 check=True, capture_output=True, text=True).stdout
        for line in listing.splitlines():
            source, _, license_text = line.partition("\t")
            licenses.setdefault(source, set()).add(license_text)
    items = []
    for line in (payload / "licenses" / "SOURCES.txt").read_text(encoding="utf-8").splitlines():
        if not line.endswith(".src.rpm"):
            continue
        name, version, release = line.removesuffix(".src.rpm").rsplit("-", 2)
        item = component(name, f"{version}-{release}",
                         purl=f"pkg:rpm/fedora/{quote(name, safe='')}@{quote(f'{version}-{release}', safe='')}?arch=src")
        if line in licenses:
            item["licenses"] = [{"license": {"name": text}} for text in sorted(licenses[line])]
        items.append(item)
    if not items:
        raise SystemExit("error: licenses/SOURCES.txt names no source package")
    return items


def setup_programs(platform: str) -> list[dict]:
    items = []
    for tool in json.loads(TOOLS_LOCK.read_text(encoding="utf-8"))["tools"]:
        if tool["platform"] == platform:
            items.append(component(
                tool["title"], tool["version"], license=tool["license"], url=tool["homepage"],
                purl=generic_purl(tool["name"], tool["version"], tool["url"], tool["sha256"]),
                kind="application", delivery="installed by setup", description=tool["feature"],
                hashes=[{"alg": "SHA-256", "content": tool["sha256"]}]))
    items.append(component(
        "Oh My Pi (omp)", license="MIT", url="https://omp.sh", kind="application",
        delivery="installed by setup",
        description="The Copilot runtime. No version is pinned here: setup installs the newest "
                    "stable one from its own build service, and it is kept up to date."))
    return items


def build(payload: Path, platform: str, version: str) -> tuple[dict, list[str]]:
    listing = json.loads((payload / "payload-manifest.v1.json").read_text(encoding="utf-8"))
    manifest = {entry["path"]: entry["sha256"] for entry in listing["files"]}
    if (listing["version"], f"{listing['platform']}-{listing['arch']}") != (version, platform):
        raise SystemExit(f"error: the payload is {listing['version']} for {listing['platform']}-{listing['arch']}")

    lock = json.loads(PYTHON_LOCK.read_text(encoding="utf-8"))
    archive = lock["archives"][platform]
    cpython = component(
        "CPython", lock["python"], license="PSF-2.0", url=lock["project"], kind="platform",
        purl=generic_purl("cpython", lock["python"], archive["url"], archive["sha256"]),
        cpe=f"cpe:2.3:a:python:python:{lock['python']}:*:*:*:*:*:*:*",
        description=f"The python-build-standalone build of {lock['release']}.",
        components=files(manifest, CPYTHON))
    natives, native_edges = native(platform, manifest)
    packages, edges = python_packages(payload, platform, manifest)
    edges += [(cpython["bom-ref"] if outer == "CPython" else outer, inner) for outer, inner in native_edges]

    # The browser package carries Node.js for its driver.
    node = [path for path in manifest if re.search(r"/site-packages/playwright/driver/node(\.exe)?$", path)]
    if node:
        reported = subprocess.run([str(payload / node[0]), "--version"], check=True,
                                  capture_output=True, text=True).stdout.strip().lstrip("v")
        item = component("Node.js", reported, license="MIT", url="https://nodejs.org",
                         purl=generic_purl("node", reported), kind="application",
                         cpe=f"cpe:2.3:a:nodejs:node.js:{reported}:*:*:*:*:*:*:*",
                         components=files(manifest, node))
        natives.append(item)
        edges += [(package["bom-ref"], item["bom-ref"]) for package in packages if package["name"] == "playwright"]

    unknown: list[str] = []
    if platform == "windows-x86_64":
        natives.append(component(
            "Microsoft Visual C++ runtime", file_version(payload / "vcruntime140.dll"),
            license="LicenseRef-Microsoft-Visual-Studio-Redistributable",
            url="https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist",
            components=files(manifest, MSVC)))
        listed = {child["name"] for item in (cpython, *natives) for child in item.get("components", ())}
        unknown = [path for path in sorted(manifest)
                   if path.lower().endswith((".dll", ".exe")) and path not in listed
                   and not path.startswith(RUNTIME[platform]) and not matches(path, OWN)]
        natives += [{**child, "description": "Belongs to no component in packaging/native_components.json."}
                    for child in files(manifest, unknown)]
    else:
        natives += system_packages(payload)

    components = [cpython, *natives, *packages, *setup_programs(platform)]
    product = component("Chudware", version, license="MIT", url="https://chudware.com", kind="application",
                        purl=f"pkg:github/chudware-foundation/chudware@v{version}",
                        supplier={"name": "Chudware Foundation", "url": ["https://chudware.com"]})
    del product["scope"], product["properties"]
    needed: dict[str, set[str]] = {}
    for outer, inner in edges:
        needed.setdefault(outer, set()).add(inner)
    inside = {inner for _outer, inner in native_edges}
    needed[product["bom-ref"]] = {item["bom-ref"] for item in components} - inside
    sbom = {
        "bomFormat": "CycloneDX", "specVersion": "1.6",
        "serialNumber": f"urn:uuid:{uuid.uuid4()}", "version": 1,
        "metadata": {
            "timestamp": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "tools": {"components": [{"type": "application", "name": "packaging/generate_sbom.py", "version": version}]},
            "authors": [{"name": "Chudware Foundation"}],
            "component": product,
            "properties": [{"name": "chudware:platform", "value": platform}],
        },
        "components": components,
        "dependencies": [{"ref": item["bom-ref"], "dependsOn": sorted(needed.get(item["bom-ref"], ()))}
                         for item in (product, *components)],
    }
    return sbom, unknown


def check() -> list[str]:
    """What native_components.json gets wrong about the build in this checkout."""
    table = json.loads(NATIVE.read_text(encoding="utf-8"))
    problems, known = [], set(table["not_shipped"])
    for entry in table["components"]:
        where, pins = entry.get("pinned_in", []), entry.get("pins", {})
        paths = [REPO / name for name in ([where] if isinstance(where, str) else where)]
        if gone := [path.name for path in paths if not path.is_file()]:
            problems.append(f"{entry['name']}: {', '.join(gone)} is gone")
            continue
        text = b"".join(path.read_bytes() for path in paths).decode("utf-8", "ignore")
        for pin in [pins] if isinstance(pins, str) else pins.values():
            known.add(pin)
            if pin not in text:
                problems.append(f"{entry['name']}: {pin} is not in {where} any more; "
                                "update its pin, version, licence and files")
    for pattern in BUILD_FILES:
        for path in sorted(REPO.glob(pattern)):
            text = path.read_text(encoding="utf-8")
            fetched = re.findall(r"chudware_populate_pinned_git\(\s*\S+\s+https\S+\s+([0-9a-f]{40})\b", text)
            fetched += re.findall(r"_COMMIT \"([0-9a-f]{40})\"", text)
            fetched += re.findall(r"(?i)sha256\"?\s*=?\s*\"?([0-9a-f]{64})\b", text)
            for call in re.findall(r"chudware_authenticated_archive\(([^)]*)\)", text):
                fetched += re.findall(r"\b[0-9a-f]{64}\b", call)
            problems += [f"{path.name} downloads {pin}, which is not in the table"
                         for pin in dict.fromkeys(fetched) if pin not in known]
    return problems


def main(argv: list[str] | None = None) -> int:
    if (sys.argv[1:] if argv is None else argv) == ["--check"]:
        problems = check()
        for problem in problems:
            print(f"packaging/native_components.json: {problem}")
        if not problems:
            print("packaging/native_components.json matches what the native build downloads.")
        return bool(problems)
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--payload", type=Path, required=True)
    parser.add_argument("--platform", choices=PLATFORMS, required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args(argv)
    sbom, unknown = build(args.payload.resolve(), args.platform, args.version)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(sbom, indent=1, ensure_ascii=False) + "\n", encoding="utf-8", newline="\n")
    if unknown:
        mark = "::warning::" if os.environ.get("GITHUB_ACTIONS") else "warning: "
        print(f"{mark}packaging/native_components.json does not say where these come from: {', '.join(unknown)}")
    print(f"{args.out}: {len(sbom['components'])} components")
    return 0


if __name__ == "__main__":
    sys.exit(main())
