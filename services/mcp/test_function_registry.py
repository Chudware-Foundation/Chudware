"""Looking up tool functions needs no MCP server."""
import subprocess
import sys

from services.mcp.function_registry import FunctionRegistry


def test_keeps_the_first_function_of_a_name():
    registry = FunctionRegistry()

    @registry.tool()
    def plain():
        return 1

    registry.tool(name="plain")(lambda: 2)
    registry.tool(name="named", description="x")(lambda: 3)
    assert registry.get("plain") is plain
    assert registry.get("named")() == 3
    assert registry.get("other") is None


def test_the_reverse_engineering_panel_loads_neither_the_server_nor_opencv():
    code = ("import sys\n"
            "from services.reveng import worker_rpc\n"
            "assert worker_rpc._tools().get('list_reveng_sessions')\n"
            "print(sorted({'mcp', 'cv2', 'OCP'} & set(sys.modules)))\n")
    out = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, timeout=120)
    assert out.stdout.splitlines()[-1:] == ["[]"], out.stdout + out.stderr
