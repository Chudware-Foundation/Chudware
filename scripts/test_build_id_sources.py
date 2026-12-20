"""The generated build id changes with every commit, so only small sources may include it."""
from pathlib import Path

CORE = Path(__file__).resolve().parents[1] / "core"


def test_only_the_version_sources_include_the_generated_id():
    users = {path.relative_to(CORE).as_posix()
             for folder in CORE.iterdir() if folder.is_dir() and not folder.name.startswith("build")
             for path in folder.rglob("*") if path.suffix in (".cpp", ".h")
             if '#include "version_info.h"' in path.read_text(encoding="utf-8")}
    assert users == {"api/build_id.cpp", "hostd/build_info.cpp"}


def test_only_the_small_version_sources_use_the_generated_product_header():
    host = CORE.parent / "host/src"
    users = {path.relative_to(host).as_posix()
             for path in host.rglob("*") if path.suffix in (".cpp", ".h")
             if '#include "api/chudware_version.h"' in path.read_text(encoding="utf-8")}
    assert users == {"core/product_version.cpp"}
    daemon = {path.relative_to(CORE).as_posix()
              for path in (CORE / "hostd").rglob("*") if path.suffix in (".cpp", ".h")
              if '#include "api/chudware_version.h"' in path.read_text(encoding="utf-8")}
    assert daemon == {"hostd/build_info.cpp"}
