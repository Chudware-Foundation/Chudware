"""The bearing_life tool must let the engine see which factors were not given."""
import json

from mcp.server.fastmcp import FastMCP

from services.mcp import mechanical_tools


def _tool(monkeypatch, name):
    sent = {}

    def call(method, params):
        sent.update(params, method=method)
        return {'ok': True}

    monkeypatch.setattr(mechanical_tools.cb, 'call', call)
    mcp = FastMCP('test')
    mechanical_tools.register_mechanical_tools(mcp)
    return mcp._tool_manager.get_tool(name).fn, sent


def test_factors_left_out_are_not_sent_as_numbers(monkeypatch):
    # X = 1, Y = 0 as defaults made an axial load vanish from the equivalent load.
    bearing_life, sent = _tool(monkeypatch, 'bearing_life')
    assert json.loads(bearing_life(C=50900, Fr=1000, Fa=3000))['ok'] is True
    assert sent['method'] == 'bearing_life' and sent['Fa'] == 3000
    assert sent['X'] is None and sent['Y'] is None and sent['C0'] is None


def test_gear_factors_left_out_are_not_sent_as_numbers(monkeypatch):
    gear_check, sent = _tool(monkeypatch, 'gear_check')
    gear_check(Wt=500, module=2.5, face_width=25, pitch_diameter=60, J=.4, I=.12, Kv=1.3, mate_teeth=60)
    assert sent['Kv'] == 1.3 and sent['mate_teeth'] == 60
    assert all(sent[k] is None for k in ('Ko', 'Ks', 'Km', 'KB', 'Cf'))


def test_static_rating_reaches_the_engine(monkeypatch):
    bearing_life, sent = _tool(monkeypatch, 'bearing_life')
    bearing_life(C=50900, Fr=3500, Fa=1000, C0=24000)
    assert sent['C0'] == 24000
