"""Regression cases for cross-domain test selection around shared helpers."""
from __future__ import annotations

from pathlib import Path

import pytest

from scripts import change_impact, test_lite


BRIDGE = 'services/mcp/core_bridge.py'
COMMON = 'services/mcp/cad_common.py'
GUARD = b'''def _check_doc_identity(start, seen):
    if start != seen:
        hint = f"open {seen}" if seen else "retry"
        raise CoreError(hint, code="doc_id_reissued")

def call(method):
    return send(method)
'''
VIEW = b'''def _doc(name):
    raise _doc_error(name, hint=f"open {name}")

def _annotate_render(image):
    return image
'''


@pytest.mark.parametrize('prior, updated', [
    (b'start != seen', b'start == seen'),
    (b'{seen}', b'{start}'),
    (b'{seen}', b'{seen!r}'),
    (b'if seen else', b'if start else'),
    (b'doc_id_reissued', b'missing'),
    (b'send(method)', b'send(method, wait=True)'),
    (b'def call', b'@register\ndef call'),
    (b'def call', b'def ('),
])
def test_other_changes_keep_all_importers(prior, updated):
    after = GUARD.replace(b'retry', b'reopen').replace(prior, updated)
    assert not change_impact.affected(BRIDGE, GUARD, after)


def test_view_body_and_document_hints_can_change_together():
    after = VIEW.replace(b'open {name}', b'reopen {name}').replace(b'return image', b'return _depth_pair(image)')
    after += b'\ndef _depth_pair(image):\n    return (image, image)\n'
    impacts = change_impact.affected(COMMON, VIEW, after)
    assert any(i.includes('render', '') for i in impacts)
    assert any(i.includes('agent', '') for i in impacts)
    assert any(i.includes('other', 'from mod import _annotate_render') for i in impacts)
    assert any(i.includes('other', 'common._doc(None)') for i in impacts)
    assert all(not i.includes('other', 'monkeypatch.setattr(sim, "_doc", fake)') for i in impacts)
    assert not change_impact.affected(COMMON, VIEW, after.replace(b'{name}', b'{name()}'))
    assert not change_impact.affected(COMMON, VIEW, after.replace(b'def _depth', b'@register\ndef _depth'))
    assert not change_impact.affected(COMMON, VIEW, after.replace(b'pair(image):', b'pair(image=get()):'))
    assert not change_impact.affected(COMMON, VIEW, after.replace(b'pair(image):', b'pair(image: make_type()):'))
    assert not change_impact.affected(COMMON, VIEW, after.replace(b'render(image):', b'render(image=None):'))
    assert not change_impact.affected(COMMON, VIEW, after + b'\nimport other\n')
    assert not change_impact.affected(COMMON, VIEW, VIEW)
    assert not change_impact.affected(COMMON, after, VIEW)


def test_optional_render_input_needs_deferred_annotations_and_literal_default():
    before = b'from __future__ import annotations\n' + VIEW
    after = before.replace(b'render(image):', b'render(image, depth: Optional[str] = None):')
    assert change_impact.affected(COMMON, before, after)
    assert not change_impact.affected(COMMON, before, after.replace(b'= None', b'= load()'))
    assert not change_impact.affected(COMMON, before.split(b'\n', 1)[1], after.split(b'\n', 1)[1])


def test_narrowed_bridge_keeps_all_other_reasons_to_run(tmp_path, monkeypatch):
    mcp = tmp_path / 'services/mcp'
    mcp.mkdir(parents=True)
    bridge = tmp_path / BRIDGE
    bridge.write_bytes(GUARD.replace(b'open {seen}', b'reopen {seen}'))
    (mcp / 'other.py').write_text('def other(): pass\n')
    tests = {
        'agent': '',
        'direct': 'assert exc.code == "doc_id_reissued"',
        'indirect': 'assert exc.code == "doc_id_reissued"',
        'unowned': '',
        'changed': '',
        'both': 'from services.mcp import other',
        'unrelated': '',
        'wildcard': 'from services.mcp.core_bridge import *',
        'mcp_freshness': '',
    }
    paths = {k: f'services/mcp/test_{k}.py' for k in tests}
    for k, extra in tests.items():
        imports = '' if k == 'indirect' else 'from services.mcp import core_bridge\n'
        (tmp_path / paths[k]).write_text(f'{imports}def test_{k}(): pass\n{extra}\n')
    manifest = test_lite.test_suites.Manifest(
        {'agent': 'Agent', 'sim': 'Simulation'}, {},
        {'agent': [paths['agent']], 'sim': [p for k, p in paths.items() if k not in {'agent', 'unowned'}]})
    monkeypatch.setattr(test_lite.test_suites, 'load', lambda root: manifest)

    def baseline(root: Path, *args):
        assert root == tmp_path and args[-1] == 'base:' + BRIDGE
        return GUARD

    monkeypatch.setattr(test_lite, 'git', baseline)
    changes = [BRIDGE, 'services/mcp/other.py', paths['changed']]
    selected, _, scoped = test_lite.python_selection(tmp_path, changes, 'base')
    assert selected == set(paths.values()) - {paths['unrelated']}
    assert scoped == [BRIDGE]
    # No usable comparison, or a second change in the dispatcher, must undo the narrowing.
    monkeypatch.setattr(test_lite, 'git', lambda *args: bridge.read_bytes())
    broad = set(paths.values())
    assert test_lite.python_selection(tmp_path, changes, 'HEAD')[0] == broad

    def missing(*args):
        raise FileNotFoundError()

    monkeypatch.setattr(test_lite, 'git', missing)
    assert test_lite.python_selection(tmp_path, changes, 'missing')[0] == broad
    monkeypatch.setattr(test_lite, 'git', baseline)
    bridge.write_bytes(bridge.read_bytes().replace(b'send(method)', b'retry(method)'))
    assert test_lite.python_selection(tmp_path, changes, 'base')[0] == broad


@pytest.mark.parametrize('source, expected', [
    ('services/agent/tool_guidance/cad.py', {'tool_guidance', 'tool_options'}),
    ('services/agent/prompts/omp_cad_system.md', {'skills', 'omp_host'}),
    ('services/agent/skills/builtin/edit-part/SKILL.md', {'skills'}),
])
def test_dynamic_consumers_are_checked(tmp_path, source, expected):
    path = tmp_path / source
    path.parent.mkdir(parents=True)
    path.touch()
    with pytest.raises(ValueError, match='required test'):
        test_lite.python_selection(tmp_path, [source], 'HEAD')
    tests = {f'services/agent/test_{name}.py' for name in expected}
    for test in tests:
        (tmp_path / test).write_text('def test_data(): pass\n')
    assert test_lite.python_selection(tmp_path, [source], 'HEAD') == (tests, {source}, [])
