"""Reviewed exceptions to running every importer of a shared Python module.

Only change-selected runs consult these rules. Unknown changes, including an
edit elsewhere in the same file, keep the full importer set.
"""
from __future__ import annotations

import ast
from dataclasses import dataclass
import re


@dataclass(frozen=True)
class Impact:
    areas: frozenset[str]
    references: re.Pattern[str]

    def includes(self, owner: str | None, text: str) -> bool:
        # An unassigned test or an explicit consumer always gets to run.
        return owner is None or owner in self.areas or bool(self.references.search(text))


# Keep document/edit semantics and the callers that render or annotate views.
# The document lookup and write guard themselves are *not* scoped to these
# areas. Only the text of their recovery hints may change.
_RECOVERY = Impact(
    frozenset({'agent', 'geom', 'assembly', 'formats'}),
    # Several solver tests replace "_doc" with a fake. Keep calls and direct
    # references but don't confuse that string or a local variable with a call.
    re.compile(r'\._doc\b|\b(?:_doc(?=\s*\()|_doc_error|_check_doc_identity|_DOC_IDENTITY|note_doc_identit(?:y|ies)|'
               r'doc_id_reissued|doc_not_found|_engine_start_id)\b'),
)
_VIEWS = Impact(
    _RECOVERY.areas | {'render', 'drawing'},
    re.compile(r'\b(?:_annotate_render|_depth_pair|_depth_palette|_section_depth|_color_components|_render_view_png|'
               r'_render_annotation_caption|'
               r'render_part|cad_render_tools|cad_animation_tools|cad_eval_tools|shot_planner)\b'),
)
HINT_FUNCTIONS = {'services/mcp/core_bridge.py': '_check_doc_identity', 'services/mcp/cad_common.py': '_doc'}
_VIEW_FUNCTIONS = {'_annotate_render', '_depth_pair', '_depth_palette', '_section_depth', '_color_components',
                   '_render_annotation_caption'}


def references(path: str) -> tuple[Impact, ...]:
    if path == 'services/mcp/core_bridge.py':
        return (_RECOVERY,)
    if path == 'services/mcp/cad_common.py':
        return (_RECOVERY, _VIEWS)
    return ()


def input_tests(path: str) -> tuple[str, ...]:
    """Runtime data and dynamically loaded modules that don't appear in imports."""
    if path.startswith('services/agent/tool_guidance/') and path.endswith('.py'):
        return ('services/agent/test_tool_guidance.py', 'services/agent/test_tool_options.py')
    if path.startswith('services/agent/skills/builtin/'):
        return ('services/agent/test_skills.py',)
    if path == 'services/agent/prompts/omp_cad_system.md':
        return ('services/agent/test_skills.py', 'services/agent/test_omp_host.py')
    return ()


def _mask_text(value: ast.expr) -> None:
    """Leave the f-string expressions, conversions and conditional logic intact."""
    if isinstance(value, ast.Constant) and isinstance(value.value, str):
        value.value = ''
    elif isinstance(value, ast.JoinedStr):
        for item in value.values:
            if isinstance(item, ast.Constant):
                _mask_text(item)
    elif isinstance(value, ast.IfExp):
        _mask_text(value.body)
        _mask_text(value.orelse)


def _partition(path: str, data: bytes) -> tuple[str, dict[str, tuple[str, str, bool]], list[str]]:
    tree = ast.parse(data)
    deferred = any(isinstance(n, ast.ImportFrom) and n.module == '__future__'
                   and any(a.name == 'annotations' for a in n.names) for n in tree.body)
    views = {}
    hints = []
    remaining = []
    for node in tree.body:
        if isinstance(node, ast.FunctionDef) and node.name == HINT_FUNCTIONS[path]:
            hints.append(ast.dump(node))
            for part in ast.walk(node):
                if isinstance(part, ast.keyword) and part.arg == 'hint':
                    _mask_text(part.value)
                elif (isinstance(part, ast.Assign) and len(part.targets) == 1
                      and isinstance(part.targets[0], ast.Name) and part.targets[0].id == 'hint'):
                    _mask_text(part.value)
        if (path == 'services/mcp/cad_common.py' and isinstance(node, ast.FunctionDef)
                and node.name in _VIEW_FUNCTIONS and not node.decorator_list
                and all(isinstance(d, ast.Constant) for d in node.args.defaults + node.args.kw_defaults)):
            # Limit this to plain helpers. A new decorator or evaluated default
            # could affect the whole module at import time.
            if node.name in views:
                raise ValueError('duplicate view helper')
            body = ast.dump(node)
            node.body = []
            annotated = bool(node.returns or getattr(node, 'type_params', ()) or any(
                isinstance(arg, ast.arg) and arg.annotation for arg in ast.walk(node.args)))
            # Rendering options can be appended with a literal None default
            # without executing code at import or changing required arguments.
            if deferred and node.name == '_annotate_render':
                while node.args.args and node.args.defaults and node.args.defaults[-1].value is None:
                    node.args.args.pop()
                    node.args.defaults.pop()
            views[node.name] = ast.dump(node), body, annotated
        else:
            remaining.append(node)
    tree.body = remaining
    return ast.dump(tree), views, hints


def affected(path: str, before: bytes, after: bytes) -> tuple[Impact, ...]:
    if path not in HINT_FUNCTIONS or before == after:
        return ()
    try:
        old, old_views, old_hints = _partition(path, before)
        new, new_views, new_hints = _partition(path, after)
    except (SyntaxError, ValueError, RecursionError):
        return ()
    if old != new or old_views.keys() - new_views.keys():
        return ()
    # Keep the full importer set for remaining signature changes. A new
    # helper must be an ordinary unannotated def.
    for name, (header, _, annotated) in new_views.items():
        if (name not in old_views and annotated) or (name in old_views and header != old_views[name][0]):
            return ()
    scopes = []
    if old_hints != new_hints:
        scopes.append(_RECOVERY)
    if old_views != new_views:
        scopes.append(_VIEWS)
    return tuple(scopes)
