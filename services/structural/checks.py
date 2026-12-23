"""Disclaimer shared by the structural and building-code checks.

Member checks live in the native ``struct_check`` RPC (``core/structural/checks.cpp``);
there is no Python copy.
"""
from __future__ import annotations

# Byte-exact disclaimer string — enforced by tests
DISCLAIMER = (
    "Preliminary check — not sealed engineering. "
    "Verify with a licensed structural engineer before construction."
)
