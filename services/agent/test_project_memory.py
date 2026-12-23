"""Focused project-memory cutover tests."""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path
from unittest import mock

from services.agent import project_memory as pm


class _FakeHost:
    def __init__(self) -> None:
        self.calls: list[tuple[str, dict]] = []
        self.responses: dict[str, dict] = {
            "memory_save": {"ok": True, "ids": ["mem-17"], "stored": 1},
            "memory_search": {"ok": True, "items": []},
            "memory_status": {"ok": True, "backend": "local", "active": True},
        }
        self.error: Exception | None = None

    def memory_call(self, command: str, params: dict) -> dict:
        self.calls.append((command, dict(params)))
        if self.error is not None:
            raise self.error
        return dict(self.responses[command])


class TestProjectMemory(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.host = _FakeHost()
        self._host = mock.patch.object(pm, "_default_host", return_value=self.host)
        self._host.start()

    def tearDown(self) -> None:
        self._host.stop()
        self._tmp.cleanup()

    def test_remember_uses_process_global_host_and_preserves_fields(
        self,
    ) -> None:
        mid = pm.remember(
            self.root,
            "  Anodize   after tapping  ",
            source="reviewer",
            importance=2.0,
        )
        self.assertEqual(mid, "mem-17")
        self.assertEqual(len(self.host.calls), 1)
        command, payload = self.host.calls[0]
        self.assertEqual(command, "memory_save")
        self.assertEqual(payload["root"], str(self.root.resolve()))
        self.assertEqual(payload["content"], "Anodize after tapping")
        self.assertEqual(payload["source"], "reviewer")
        self.assertEqual(payload["importance"], 1.0)
        self.assertEqual(list(self.root.iterdir()), [])

    def test_recall_forwards_scope_and_reapplies_bounds(self) -> None:
        self.host.responses["memory_search"] = {
            "ok": True,
            "items": [
                {
                    "id": f"m-{i}",
                    "content": f"note {i}: " + ("bracket fillet detail " * 30),
                    "kind": "decision",
                    "source": "agent",
                    "importance": 0.7,
                    "score": 1.0 - i / 100,
                    "tokens": 1,
                }
                for i in range(10)
            ],
        }
        hits = pm.recall(
            self.root,
            "bracket fillet",
            limit=7,
            token_budget=80,
        )
        command, payload = self.host.calls[0]
        self.assertEqual(command, "memory_search")
        self.assertEqual(payload["root"], str(self.root.resolve()))
        self.assertEqual(payload["limit"], 7)
        self.assertGreaterEqual(len(hits), 1)
        self.assertLessEqual(len(hits), 7)
        self.assertLessEqual(sum(int(hit["tokens"]) for hit in hits), 80)
        for hit in hits:
            self.assertEqual(hit["tokens"], pm.estimate_tokens(hit["content"]))

    def test_stats_returns_actual_runtime_status(self) -> None:
        self.host.responses["memory_status"] = {
            "ok": True, "backend": "local", "active": True,
            "database": "/private/omp/store.db",
        }
        result = pm.stats(self.root)
        self.assertEqual(result["database"], "/private/omp/store.db")
        self.assertEqual(result["backend"], "local")

    def test_kind_filter_is_explicitly_unsupported(self) -> None:
        with self.assertRaisesRegex(pm.ProjectMemoryUnavailable, "kind filter"):
            pm.recall(self.root, "anything", kind="decision")
        with self.assertRaisesRegex(pm.ProjectMemoryUnavailable, "kind"):
            pm.remember(self.root, "anything", kind="decision")
        self.assertEqual(self.host.calls, [])

    def test_unavailable_is_honest_and_never_falls_back(self) -> None:
        self.host.error = RuntimeError("worker stopped")
        with self.assertRaisesRegex(pm.ProjectMemoryUnavailable, "worker stopped"):
            pm.remember(self.root, "Never silently redirect this memory")
        self.assertEqual(list(self.root.iterdir()), [])

    def test_failure_result_is_honest(self) -> None:
        self.host.responses["memory_search"] = {
            "ok": False,
            "reason": "no live Omp service",
        }
        with self.assertRaisesRegex(pm.ProjectMemoryUnavailable, "no live Omp"):
            pm.recall(self.root, "anything")


if __name__ == "__main__":
    unittest.main()
