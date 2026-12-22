"""Chudware services package."""
import os as _os

# numpy's OpenBLAS commits a ~90 MB work buffer per BLAS thread when it is imported,
# one thread per core: 370 MB of private memory in every services process on a
# 12-core PC (worker, MCP server, and the omp eval kernels that inherit this
# environment), before any work is done. The services only do small dense algebra
# (fits, transforms, camera planning), which gains nothing from more threads. An
# explicit setting from the user or a launcher still wins.
_os.environ.setdefault("OPENBLAS_NUM_THREADS", "2")
del _os

from services.net import egress as _egress

_egress.install()
del _egress
