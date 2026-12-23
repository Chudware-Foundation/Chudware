"""Full-wave electromagnetic simulation family (eigenmode / driven / time-domain).

Pluggable solver adapters (openEMS FDTD for geometry and antennas; builtin FDFD + analytic
always available; Gmsh+GetDP / Meep / Elmer scaffolded) behind the em_* worker RPCs.

License note: openEMS (GPL) runs as a separate program, see openems.py. The Meep, GetDP and Elmer entries
only detect an installation. See docs/reference/EM_SIMULATION.md.
"""

from .adapters import EmAdapter, EmSolverError, registry, select_adapter  # noqa: F401
from .worker_rpc import WORKER_METHODS  # noqa: F401
