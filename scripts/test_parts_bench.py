"""The weekly Parts Library audit compares identical probes in isolated trees."""
from __future__ import annotations

import subprocess

import pytest

from scripts import parts_bench as bench


def test_compare_discards_warmups_and_balances_order(monkeypatch, tmp_path):
    calls = []

    def sample(tree):
        calls.append(tree)
        return len(calls)

    monkeypatch.setattr(bench, "_sample", sample)
    assert bench._compare(tmp_path) == {"base": [3, 6, 7, 10], "head": [4, 5, 8, 9]}
    assert calls == [tmp_path, bench.ROOT] + [tmp_path, bench.ROOT, bench.ROOT, tmp_path] * 2


def test_summary_flags_sustained_changes_and_quality_loss():
    def result(cold, warm, count, hits):
        return {
            "index": {"cold_ms": cold, "warm_ms": warm, "count": count},
            "search_ms": {"mean": 0.1, "max": 0.5},
            "relevance": {"hits": hits, "total": 20, "mrr": hits / 20, "false_confident": 0},
        }

    base = result(100, 0.2, 200, 20)
    head = result(120, 0.8, 180, 19)
    out = bench._summary({"base": [base] * 4, "head": [head] * 3 + [result(900, 20, 180, 19)]})
    assert "120.00 | +20.0% **review**" in out
    assert out.count("**review**") == 1
    assert "Catalog size changed" in out and "Search relevance fell" in out


def test_sample_uses_requested_tree_and_private_cache(tmp_path, monkeypatch):
    # A baseline only needs services. Its own benchmark may be absent or stale.
    parts = tmp_path / "services" / "parts"
    parts.mkdir(parents=True)
    (parts.parent / "__init__.py").touch()
    (parts / "hub.py").write_text("""
import os
from pathlib import Path

class PartsHub:
    def bootstrap(self):
        cache = Path(os.environ["CHUDWARE_PARTS_INDEX_CACHE"])
        assert cache.parent == Path(os.environ["APPDATA"])
        self.source = "cache" if cache.exists() else "fresh"
        cache.touch()

    def index_status(self):
        return {"source": self.source, "count": 42}

    def search(self, query, *, limit, include_live):
        assert not include_live
        return []
""", encoding="utf-8")
    user_cache = tmp_path / "user.sqlite"
    monkeypatch.setenv("CHUDWARE_PARTS_INDEX_CACHE", str(user_cache))
    result = bench._sample(tmp_path)
    assert result["index"]["count"] == 42
    assert [r["query"] for r in result["rows"]] == [p[0] for p in bench.PROBES]
    assert not user_cache.exists()

    # A second cold build is not a warm sample.
    (parts / "hub.py").write_text((parts / "hub.py").read_text().replace(
        "cache.touch()", "pass"), encoding="utf-8")
    with pytest.raises(subprocess.CalledProcessError):
        bench._sample(tmp_path)
