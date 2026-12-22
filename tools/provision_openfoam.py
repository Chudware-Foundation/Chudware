"""Set up and check the OpenFOAM that ``services.sim.openfoam`` runs.

    python -m tools.provision_openfoam            # which build is found, and does it compute right?
    python -m tools.provision_openfoam --install  # set up the official v2412 build first

``--install`` does what Chudware's own setup does by itself (services/installer/tool_setup.py):
it unpacks the official openfoam.com v2412 packages, pinned by SHA-256 in tools.lock.json, into
Chudware's tools folder. No administrator rights and no package manager are needed.

Any build found, wherever it came from, must first reproduce an exact flow
(services/sim/foam_check.py) and is refused if it does not. OpenFOAM transposes the velocity
gradient in place through pointers declared as never overlapping, so some compilers and flags
get the viscous stress wrong with no sign of trouble; both conda-forge 2412 builds do:

    https://github.com/conda-forge/openfoam-feedstock/issues/8
    https://gitlab.com/openfoam/core/openfoam/-/issues/3166

OpenFOAM is GPL and always runs as a separate process.
"""

from __future__ import annotations

import argparse
import sys

from services.installer import tool_setup
from services.sim.foam_runner import FoamError, get_runner, reset_cache


def install() -> bool:
    def announce(text: str) -> None:
        print(f"[provision] {text}...", flush=True)

    # 7-Zip unpacks the Windows installer; it is not in the Linux list.
    result = tool_setup.run(announce=announce, only={"openfoam", "sevenzip", "sevenzip-bootstrap"})
    for title, reason in result["failed"].items():
        print(f"[provision] {title}: {reason}")
    if result["state"] == "off":
        print("[provision] setup is switched off by CHUDWARE_NO_AUTO_SETUP")
    return not result["failed"] and result["state"] == "ready"


def report() -> int:
    """Print the build in use and whether it passes the exact-flow check; 0 if it does."""
    reset_cache()
    runner = get_runner()
    if runner is None:
        print("[provision] no OpenFOAM found; run with --install")
        return 1
    try:
        runner.require_sound()
    except FoamError as exc:
        print(f"[provision] {exc}")
        return 1
    print(f"[provision] {runner.version()} reproduces the exact flow; ready")
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="Set up and check OpenFOAM.")
    parser.add_argument("--install", action="store_true", help="set up the official v2412 build")
    args = parser.parse_args(argv)
    if args.install and not install():
        return 1
    return report()


if __name__ == "__main__":
    sys.exit(main())
