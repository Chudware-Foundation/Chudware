"""When an online session auto-compacts: the token threshold of each model.

Settings → AI → Compaction sets ``agent.compaction.threshold_tokens`` (one threshold for
every model; absent = Chudware's per-model defaults) and ``agent.compaction.model_thresholds``
(``{"provider/model-id" or "provider/prefix*": tokens}``, the most specific selector wins).
Chudware's defaults: every Anthropic model compacts at 400k, any other model at 500k when its
context window is at least 1M tokens and at 250k otherwise, never above 90% of the window.

OMP applies them per model through its own settings (``omp_settings``): a fixed global
``compaction.thresholdTokens`` plus a ``compaction.modelThresholds`` record whose ``"f<N>"``
values are fixed trigger points. OMP picks the entry of whichever model a session or
sub-agent runs, so a mid-session model switch needs no new settings, and an entry above a
model's standard window opens its extended window (OMP's tier rule). Only Anthropic's
wildcard and the per-model entries that differ from the global value are emitted; per-model
entries need the model's context window, which the worker records from OMP's catalog
(``record_windows``, called by ``omp_models_list``).

The GUI mirrors :func:`resolve` to show the threshold of the selected model
(``host/src/ui/settings_modal.cpp`` ``compactionThresholdFor``); keep the two in step.
"""
from __future__ import annotations

import json
import logging
import os
import tempfile
import threading
from collections.abc import Iterable, Mapping
from pathlib import Path
from typing import Any

from services import file_lock, paths

_LOG = logging.getLogger("chudware.compaction_threshold")

DEFAULT_ANTHROPIC_TOKENS = 400_000
DEFAULT_LARGE_WINDOW_TOKENS = 500_000
DEFAULT_TOKENS = 250_000
#: A non-Anthropic model with at least this window gets DEFAULT_LARGE_WINDOW_TOKENS.
LARGE_WINDOW = 1_000_000
#: A default never exceeds this share of the model's window.
WINDOW_SHARE = 0.9
MIN_TOKENS = 10_000
MAX_TOKENS = 10_000_000
_MAX_OVERRIDES = 64
_MAX_SELECTOR = 256
_MAX_WINDOWS = 5_000
_ANTHROPIC_SELECTOR = "anthropic/*"

_windows_lock = threading.Lock()


def is_anthropic(provider: str, model_id: str) -> bool:
    """Anthropic's own provider, or a Claude model served by another provider."""
    return provider == "anthropic" or "claude" in model_id.lower()


def clamp_to_window(tokens: int, window: int) -> int:
    """``tokens``, lowered to 90% of a known ``window``."""
    return min(tokens, int(window * WINDOW_SHARE)) if window > 0 else tokens


def default_tokens(provider: str, model_id: str, window: int) -> int:
    """Chudware's default threshold for one model (``window`` 0 = unknown)."""
    if is_anthropic(provider, model_id):
        base = DEFAULT_ANTHROPIC_TOKENS
    else:
        base = DEFAULT_LARGE_WINDOW_TOKENS if window >= LARGE_WINDOW else DEFAULT_TOKENS
    return clamp_to_window(base, window)


def selector_error(selector: Any) -> str | None:
    """Why ``selector`` is not a valid OMP model selector (None when it is)."""
    if not isinstance(selector, str) or not selector or len(selector) > _MAX_SELECTOR:
        return "expected a non-empty string"
    star = selector.find("*")
    if star != -1 and star != len(selector) - 1:
        return "`*` is only allowed as the last character"
    slash = selector.find("/")
    if slash <= 0 or slash == len(selector) - 1:
        return "expected `provider/model-id` or a `provider/prefix*` selector"
    return None


def selector_matches(selector: str, provider: str, model_id: str) -> bool:
    key = f"{provider}/{model_id}"
    return key == selector or (selector.endswith("*") and key.startswith(selector[:-1]))


def _tokens(value: Any, where: str) -> int:
    if isinstance(value, bool) or not isinstance(value, int) or not MIN_TOKENS <= value <= MAX_TOKENS:
        raise ValueError(f"{where} must be a whole number of tokens from {MIN_TOKENS} to {MAX_TOKENS}")
    return value


def parse_threshold_tokens(raw: Any) -> int | None:
    """``agent.compaction.threshold_tokens``: None (model defaults) or a token count."""
    if raw is None:
        return None
    return _tokens(raw, "agent.compaction.threshold_tokens")


def parse_model_thresholds(raw: Any) -> dict[str, int]:
    """``agent.compaction.model_thresholds``: ``{selector: tokens}``, validated."""
    if raw is None:
        return {}
    if not isinstance(raw, Mapping):
        raise ValueError("agent.compaction.model_thresholds must be an object")
    if len(raw) > _MAX_OVERRIDES:
        raise ValueError(f"agent.compaction.model_thresholds holds more than {_MAX_OVERRIDES} entries")
    result: dict[str, int] = {}
    for selector, value in raw.items():
        error = selector_error(selector)
        if error:
            raise ValueError(f"agent.compaction.model_thresholds key {selector!r}: {error}")
        result[selector] = _tokens(value, f"agent.compaction.model_thresholds[{selector!r}]")
    return result


def _override_for(overrides: Mapping[str, int], provider: str, model_id: str) -> tuple[str, int] | None:
    """OMP's rule: an exact key wins, else the longest matching prefix."""
    exact = f"{provider}/{model_id}"
    if exact in overrides:
        return exact, overrides[exact]
    best: tuple[str, int] | None = None
    for selector, value in overrides.items():
        if selector.endswith("*") and selector_matches(selector, provider, model_id):
            if best is None or len(selector) > len(best[0]):
                best = (selector, value)
    return best


def resolve(provider: str, model_id: str, window: int, threshold_tokens: int | None,
            overrides: Mapping[str, int]) -> tuple[int, str]:
    """The threshold one model compacts at and where it comes from.

    Source: the matching override selector, ``"global"`` or ``"default"``. The value is
    the configured trigger; OMP itself still caps a trigger at or above the window to the
    window minus its reserve.
    """
    match = _override_for(overrides, provider, model_id)
    if match is not None:
        return match[1], match[0]
    if threshold_tokens is not None:
        return clamp_to_window(threshold_tokens, window), "global"
    return default_tokens(provider, model_id, window), "default"


def omp_settings(threshold_tokens: int | None, overrides: Mapping[str, int],
                 windows: Mapping[str, int] | None = None) -> dict[str, Any]:
    """OMP ``compaction.*`` keys that make every model compact at :func:`resolve`'s value.

    ``windows`` maps ``provider/model-id`` to its context window (the recorded catalog).
    Deterministic for equal inputs (sorted keys), so a session's settings stay stable.
    """
    fallback = threshold_tokens if threshold_tokens is not None else DEFAULT_TOKENS
    entries: dict[str, str] = {}
    if threshold_tokens is None:
        entries[_ANTHROPIC_SELECTOR] = f"f{DEFAULT_ANTHROPIC_TOKENS}"
    for key, window in sorted((windows or {}).items()):
        provider, _, model_id = key.partition("/")
        if not provider or not model_id or _override_for(overrides, provider, model_id):
            continue
        tokens, _source = resolve(provider, model_id, window, threshold_tokens, {})
        inherited = (DEFAULT_ANTHROPIC_TOKENS
                     if threshold_tokens is None and provider == "anthropic" else fallback)
        if tokens != inherited and selector_error(key) is None:
            entries[key] = f"f{tokens}"
    for selector, tokens in sorted(overrides.items()):
        entries[selector] = f"f{tokens}"
    return {
        "thresholdTokens": fallback,
        "modelThresholdsEnabled": True,
        "modelThresholds": dict(sorted(entries.items())),
    }


# --------------------------------------------------------------------------- window record

def windows_path() -> Path:
    return paths.CACHE / "model_windows.json"


def load_windows() -> dict[str, int]:
    """The recorded ``provider/model-id`` → context window map ({} when none yet)."""
    try:
        raw = json.loads(file_lock.read_text(windows_path()))
    except (OSError, ValueError):
        return {}
    if not isinstance(raw, dict):
        return {}
    return {key: value for key, value in raw.items()
            if isinstance(key, str) and isinstance(value, int) and not isinstance(value, bool)
            and value > 0}


def record_windows(models: Iterable[Mapping[str, Any]]) -> None:
    """Remember the catalog's windows for the per-model thresholds (best effort)."""
    windows: dict[str, int] = {}
    for model in models:
        provider, model_id = model.get("provider"), model.get("id")
        window = model.get("contextWindow")
        if (isinstance(provider, str) and isinstance(model_id, str) and isinstance(window, int)
                and not isinstance(window, bool) and window > 0):
            windows[f"{provider}/{model_id}"] = window
        if len(windows) >= _MAX_WINDOWS:
            break
    if not windows:
        return
    path = windows_path()
    with _windows_lock:
        if load_windows() == windows:
            return
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=".model_windows-", suffix=".json")
            with os.fdopen(fd, "w", encoding="utf-8") as handle:
                json.dump(dict(sorted(windows.items())), handle, separators=(",", ":"))
            file_lock.replace(tmp, path)
        except OSError as exc:
            _LOG.warning("Could not record model context windows: %s", exc)
