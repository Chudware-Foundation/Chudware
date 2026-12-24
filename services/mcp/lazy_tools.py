"""Build each tool's argument and result schemas when they are first needed.

FastMCP builds two pydantic models and two JSON schemas per tool at registration. That was
the largest part of starting the server, and it was repeated in the private registries that
only look up a tool's function. The in-app copilot reads argument schemas but no result
schemas. ``tools/list`` and a call through the server get exactly what FastMCP would build.
"""
from __future__ import annotations

import inspect
import logging
import threading
from typing import Any

from pydantic import PrivateAttr

from mcp.server.fastmcp import FastMCP
from mcp.server.fastmcp.tools.base import Tool
from mcp.server.fastmcp.tools.tool_manager import ToolManager
from mcp.server.fastmcp.utilities.context_injection import find_context_parameter
from mcp.server.fastmcp.utilities.func_metadata import FuncMetadata, func_metadata

logger = logging.getLogger(__name__)

_LAZY_FIELDS = ("parameters", "fn_metadata", "context_kwarg")
_BUILD_LOCK = threading.RLock()
# Return annotation -> metadata of a stand-in function called "tool" with that annotation.
_RESULTS: dict[Any, FuncMetadata] = {}


def _stand_in(name: str, signature: inspect.Signature):
    """A function with that name and signature; the schema builders read nothing else."""
    def fn():
        pass
    fn.__name__ = name
    fn.__signature__ = signature
    fn.__annotations__ = {p.name: p.annotation for p in signature.parameters.values()
                          if p.annotation is not p.empty}
    return fn


def _result_metadata(annotation: Any) -> FuncMetadata:
    """The result half of FastMCP's metadata, built once per return annotation."""
    known = _RESULTS.get(annotation)
    if known is None:
        fn = _stand_in("tool", inspect.Signature(return_annotation=annotation))
        known = _RESULTS[annotation] = func_metadata(fn)
    return known


def _metadata(fn, skip_names: list[str]) -> FuncMetadata:
    try:
        result = _result_metadata(fn.__signature__.return_annotation)
    except TypeError:  # an unhashable annotation
        return func_metadata(fn, skip_names=skip_names)
    meta = func_metadata(fn, skip_names=skip_names, structured_output=False)
    schema = result.output_schema
    if schema is not None:
        # FastMCP titles the wrapper model after the function.
        title = schema.get("title")
        if title in ("toolOutput", "toolDictOutput"):
            schema = {**schema, "title": fn.__name__ + title.removeprefix("tool")}
        meta.output_schema = schema
        meta.output_model = result.output_model
        meta.wrap_output = result.wrap_output
    return meta


class LazyTool(Tool):
    """A registered tool whose schemas and context parameter are worked out on first read."""

    _described: Any = PrivateAttr()

    @classmethod
    def register(cls, fn, name=None, title=None, description=None, annotations=None,
                 icons=None, meta=None) -> "LazyTool":
        if (name or fn.__name__) == "<lambda>":
            raise ValueError("You must provide a name for lambda functions")
        tool = cls.model_construct(
            fn=fn,
            name=name or fn.__name__,
            title=title,
            description=description or fn.__doc__ or "",
            is_async=inspect.iscoroutinefunction(fn),
            annotations=annotations,
            icons=icons,
            meta=meta,
        )
        del tool.__dict__["context_kwarg"]  # the field's default would hide the lazy value
        # Evaluate the annotations now, in registration order. ``typing`` caches equal unions,
        # so the order of ``int | str`` in a schema depends on which tool is evaluated first,
        # and a changed schema costs the model provider's prompt cache.
        tool._described = _stand_in(fn.__name__, inspect.signature(fn, eval_str=True))
        return tool

    def __getattr__(self, item):
        if item not in _LAZY_FIELDS:
            return super().__getattr__(item)
        with _BUILD_LOCK:
            fields = self.__dict__
            if item not in fields:
                fn = self._described
                context = find_context_parameter(fn)
                meta = _metadata(fn, [context] if context is not None else [])
                fields["context_kwarg"] = context
                fields["parameters"] = meta.arg_model.model_json_schema(by_alias=True)
                fields["fn_metadata"] = meta
            return fields[item]


class LazyToolManager(ToolManager):
    def add_tool(self, fn, name=None, title=None, description=None, annotations=None,
                 icons=None, meta=None, structured_output=None) -> Tool:
        if structured_output is not None:  # an explicit choice, not derived from the annotation
            return super().add_tool(fn, name, title, description, annotations, icons, meta,
                                    structured_output)
        tool = LazyTool.register(fn, name, title, description, annotations, icons, meta)
        if tool.name in self._tools and self.warn_on_duplicate_tools:
            logger.warning("Tool already exists: %s", tool.name)
        return self._tools.setdefault(tool.name, tool)


def function_registry(name: str) -> FastMCP:
    """A private server for ``register_*_tools``, used to look up the plain functions."""
    server = FastMCP(name)
    server._tool_manager = LazyToolManager()
    return server
