"""The on-demand tool schemas are the ones FastMCP builds at registration."""
from __future__ import annotations

import asyncio
import subprocess
import sys
from typing import Any

import pytest
from mcp.server.fastmcp import Context, FastMCP
from mcp.server.fastmcp.tools.base import Tool

from services.mcp.lazy_tools import LazyToolManager


def lazy_server() -> FastMCP:
    server = FastMCP("t")
    server._tool_manager = LazyToolManager()
    return server


def test_every_registered_tool_lists_the_schemas_fastmcp_builds():
    from services.mcp.server import mcp

    listed = {t.name: t for t in asyncio.run(mcp.list_tools())}
    assert len(listed) > 400
    for name, tool in mcp._tool_manager._tools.items():
        eager = Tool.from_function(tool._described, name=name, description=tool.description)
        assert listed[name].inputSchema == eager.parameters, name
        assert listed[name].outputSchema == eager.output_schema, name
        assert listed[name].description == eager.description, name
        assert tool.fn_metadata.wrap_output == eager.fn_metadata.wrap_output, name
        assert tool.context_kwarg == eager.context_kwarg, name


def test_importing_the_server_builds_no_schemas():
    code = ("from services.mcp.server import mcp; "
            "built = [n for n, t in mcp._tool_manager._tools.items() if 'parameters' in t.__dict__]; "
            "assert not built, built")
    subprocess.run([sys.executable, "-c", code], check=True, timeout=120)


def test_results_convert_and_validate_per_annotation():
    server = lazy_server()

    @server.tool()
    def text(n: int = 1) -> str:
        return "a" * n

    @server.tool()
    def table() -> dict[str, Any]:
        return {"ok": True}

    @server.tool()
    async def echo(value: list[int], ctx: Context) -> list[int]:
        assert ctx is not None
        return value

    @server.tool()
    def plain():
        return {"ok": True}

    def call(name, args):
        return asyncio.run(server.call_tool(name, args))

    assert call("text", {"n": 3})[1] == {"result": "aaa"}
    assert call("table", {})[1] == {"ok": True}
    assert call("echo", {"value": "[1, 2]"})[1] == {"result": [1, 2]}
    assert "ctx" not in server._tool_manager.get_tool("echo").parameters["properties"]
    assert server._tool_manager.get_tool("plain").output_schema is None
    with pytest.raises(Exception, match="textArguments"):
        call("text", {"n": "many"})


def test_the_first_registration_of_a_name_wins():
    server = lazy_server()
    server.add_tool(lambda: 1, name="same")
    server.add_tool(lambda: 2, name="same")
    assert server._tool_manager.get_tool("same").fn() == 1


def test_listing_the_tools_keeps_no_argument_models():
    server = lazy_server()

    @server.tool()
    def double(n: int) -> dict:
        return {"twice": n * 2}

    asyncio.run(server.list_tools())
    tool = server._tool_manager.get_tool("double")
    assert "parameters" in vars(tool) and "fn_metadata" not in vars(tool)
    assert "8" in str(asyncio.run(server.call_tool("double", {"n": "4"})))
    assert "fn_metadata" in vars(tool)
