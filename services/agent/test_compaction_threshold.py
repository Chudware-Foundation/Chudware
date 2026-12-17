"""Settings → AI → Compaction's auto-compaction threshold reaches OMP per model.

Defaults: every Anthropic model compacts at 400k, any other model at 500k when its window
is at least 1M and at 250k otherwise, never above 90% of the window. The user can set one
threshold for every model and per-model overrides. OMP receives them as a global fixed
``thresholdTokens`` plus a ``modelThresholds`` record of fixed (``"f<N>"``) triggers.
"""

from __future__ import annotations

import json

import pytest

from services import paths
from services.agent import compaction_threshold as ct
from services.agent import config as agent_config
from services.agent import worker_rpc

WINDOWS = {
    "anthropic/claude-sonnet-5-5": 1_000_000,
    "anthropic/claude-opus-5-5": 1_000_000,
    "anthropic/claude-haiku-4-5": 200_000,
    "openai-codex/gpt-5.6-sol": 1_000_000,
    "openai/gpt-5.2": 400_000,
    "openrouter/meta/llama-small": 128_000,
    "openrouter/anthropic/claude-sonnet-5-5": 1_000_000,
    "zai/glm-big": 262_144,
}


def _cfg(**compaction):
    return {"agent": {"compaction": compaction}} if compaction else {"agent": {}}


def _thresholds(cfg, windows=WINDOWS):
    _strategy, settings = agent_config.online_compaction_settings(cfg, windows=windows)
    return {key: settings[key] for key in ("thresholdTokens", "modelThresholds", "modelThresholdsEnabled")}


@pytest.mark.parametrize(("key", "expected"), [
    ("anthropic/claude-sonnet-5-5", 400_000),
    ("anthropic/claude-opus-5-5", 400_000),
    ("anthropic/claude-haiku-4-5", 180_000),         # 90% of a 200k window
    ("openrouter/anthropic/claude-sonnet-5-5", 400_000),  # Claude on another provider
    ("openai-codex/gpt-5.6-sol", 500_000),           # 1M window
    ("openai/gpt-5.2", 250_000),                     # 400k window
    ("zai/glm-big", 235_929),                        # 250k would be 95% of 262k
    ("openrouter/meta/llama-small", 115_200),        # 128k window
    ("openai/unknown-window", 250_000),              # window not recorded
])
def test_model_defaults(key, expected):
    provider, _, model = key.partition("/")
    assert ct.resolve(provider, model, WINDOWS.get(key, 0), None, {}) == (expected, "default")


def test_default_settings_reach_omp_as_fixed_triggers_for_every_model():
    settings = _thresholds(_cfg())
    assert settings["thresholdTokens"] == 250_000
    assert settings["modelThresholdsEnabled"] is True
    # Only what differs from the inherited value is listed; Sonnet and Opus inherit anthropic/*.
    assert settings["modelThresholds"] == {
        "anthropic/*": "f400000",
        "anthropic/claude-haiku-4-5": "f180000",
        "openai-codex/gpt-5.6-sol": "f500000",
        "openrouter/anthropic/claude-sonnet-5-5": "f400000",
        "openrouter/meta/llama-small": "f115200",
        "zai/glm-big": "f235929",
    }


def test_without_recorded_windows_the_defaults_still_hold_for_anthropic():
    assert _thresholds(_cfg(), windows={}) == {
        "thresholdTokens": 250_000, "modelThresholdsEnabled": True,
        "modelThresholds": {"anthropic/*": "f400000"}}


def test_global_threshold_replaces_the_defaults_and_still_respects_small_windows():
    settings = _thresholds(_cfg(threshold_tokens=150_000))
    assert settings["thresholdTokens"] == 150_000
    assert settings["modelThresholds"] == {"openrouter/meta/llama-small": "f115200"}
    assert ct.resolve("anthropic", "claude-sonnet-5-5", 1_000_000, 150_000, {}) == (150_000, "global")


def test_per_model_overrides_win_and_suppress_matching_defaults():
    overrides = {"openai-codex/*": 300_000, "anthropic/claude-opus-5-5": 600_000}
    settings = _thresholds(_cfg(model_thresholds=overrides))
    entries = settings["modelThresholds"]
    assert entries["openai-codex/*"] == "f300000"
    assert entries["anthropic/claude-opus-5-5"] == "f600000"
    # The catalog-derived default for gpt-5.6-sol would outrank the wildcard in OMP.
    assert "openai-codex/gpt-5.6-sol" not in entries
    assert ct.resolve("openai-codex", "gpt-5.6-sol", 1_000_000, None, overrides) == (
        300_000, "openai-codex/*")
    # The most specific selector wins, as in OMP.
    assert ct.resolve("openai-codex", "gpt-5.6-sol", 1_000_000, None,
                      {"openai-codex/*": 1, "openai-codex/gpt-5.6*": 2}) == (2, "openai-codex/gpt-5.6*")


def test_session_overlay_carries_the_thresholds(monkeypatch, tmp_path):
    import yaml

    from services.agent import omp_host

    monkeypatch.setattr(paths, "ROOT", tmp_path)
    path = omp_host._cad_session_overlay("off", _thresholds(_cfg()))
    tree = yaml.safe_load(open(path, encoding="utf-8").read())
    assert tree["compaction"]["modelThresholds"]["anthropic/*"] == "f400000"
    assert tree["compaction"]["thresholdTokens"] == 250_000


def test_settings_are_deterministic():
    assert json.dumps(_thresholds(_cfg())) == json.dumps(_thresholds(_cfg()))


@pytest.mark.parametrize("compaction", [
    {"threshold_tokens": 5_000},
    {"threshold_tokens": 20_000_000},
    {"threshold_tokens": "400k"},
    {"threshold_tokens": True},
    {"model_thresholds": []},
    {"model_thresholds": {"claude-sonnet-5-5": 400_000}},
    {"model_thresholds": {"anthropic/*claude": 400_000}},
    {"model_thresholds": {"anthropic/": 400_000}},
    {"model_thresholds": {"anthropic/*": 400.5}},
])
def test_invalid_thresholds_are_refused_not_replaced(compaction):
    with pytest.raises(ValueError, match="agent.compaction"):
        agent_config.online_compaction_settings({"agent": {"compaction": compaction}}, windows={})


def test_null_threshold_means_model_defaults():
    assert agent_config.get_compaction_thresholds(_cfg(threshold_tokens=None)) == (None, {})


def test_catalog_windows_are_recorded_and_read_back(monkeypatch, tmp_path):
    monkeypatch.setattr(paths, "CACHE", tmp_path / "cache", raising=False)
    assert ct.load_windows() == {}
    ct.record_windows([
        {"provider": "anthropic", "id": "claude-sonnet-5-5", "contextWindow": 1_000_000},
        {"provider": "openai", "id": "gpt-5.2", "contextWindow": 400_000},
        {"provider": "local", "id": "unknown", "contextWindow": 0},
    ])
    assert ct.load_windows() == {"anthropic/claude-sonnet-5-5": 1_000_000, "openai/gpt-5.2": 400_000}
    # online_compaction_settings reads the record when no windows are given.
    _strategy, settings = agent_config.online_compaction_settings(
        {"agent": {"compaction": {"threshold_tokens": 380_000}}})
    assert settings["modelThresholds"] == {"openai/gpt-5.2": "f360000"}


def test_models_list_records_the_windows(monkeypatch, tmp_path):
    monkeypatch.setattr(paths, "CACHE", tmp_path / "cache", raising=False)
    monkeypatch.setattr(worker_rpc, "in_cell", lambda: False)
    monkeypatch.setattr(worker_rpc, "_omp_transient_call", lambda command, params: {
        "ok": True, "models": [{"id": "gpt-5.6-sol", "provider": "openai-codex", "contextWindow": 1_000_000}]})
    assert worker_rpc._omp_models_list({}, lambda _event: None)["ok"]
    assert ct.load_windows() == {"openai-codex/gpt-5.6-sol": 1_000_000}


def test_a_demo_cell_compacts_inside_its_lanes_capped_windows(monkeypatch):
    from services.agent import demo_lane

    # The hosted demo advertises Claude at 200k: compaction starts at 90% of that (180k),
    # the point its meter marks, not OMP's reserve under a 400k trigger (170k).
    monkeypatch.setattr(agent_config, "in_cell", lambda: True)
    monkeypatch.setattr(demo_lane, "enabled", lambda *a, **k: True)
    monkeypatch.setattr(demo_lane, "models", lambda **_: [
        {"id": "claude-sonnet-5-5", "provider": "anthropic", "contextWindow": 200_000},
        {"id": "meta/llama:free", "provider": "openrouter", "contextWindow": 131_072},
        {"id": "no-window", "provider": "openrouter"},
    ])
    settings = agent_config.compaction_threshold_settings({})
    assert settings["modelThresholds"] == {
        "anthropic/*": "f400000",
        "anthropic/claude-sonnet-5-5": "f180000",
        "openrouter/meta/llama:free": "f117964",
    }
    assert settings["thresholdTokens"] == 250_000


def test_a_cell_without_a_lane_keeps_the_plain_defaults(monkeypatch):
    from services.agent import demo_lane

    monkeypatch.setattr(agent_config, "in_cell", lambda: True)
    monkeypatch.setattr(demo_lane, "enabled", lambda *a, **k: False)
    assert agent_config.compaction_threshold_settings({})["modelThresholds"] == {
        "anthropic/*": "f400000"}
