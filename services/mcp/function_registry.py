"""Look up the plain functions behind ``register_*_tools`` without an MCP server.

The reverse-engineering panel, the verifier and the reviewer call tools as functions. A
private ``FastMCP`` for that loaded the protocol library (33 MB) into workers that serve no
client, and evaluated every tool's annotations a second time.
"""
from __future__ import annotations

from collections.abc import Callable
from typing import Any


class FunctionRegistry:
    """Takes the place of the server in ``register_*_tools(mcp)`` and keeps the functions."""

    def __init__(self) -> None:
        self._functions: dict[str, Callable[..., Any]] = {}

    def tool(self, name: str | None = None, **_options: Any) -> Callable:
        def register(fn: Callable[..., Any]) -> Callable[..., Any]:
            self._functions.setdefault(name or fn.__name__, fn)
            return fn
        return register

    def get(self, name: str) -> Callable[..., Any] | None:
        return self._functions.get(name)
