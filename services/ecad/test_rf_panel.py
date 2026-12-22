"""Exercise the RF Manager worker with engine-backed PCB sessions."""

import pytest

from services.ecad.test_board_em import _board, _track
from services.mcp.ecad_common import ecad_session
from services.sim.em.worker_rpc import WORKER_METHODS


def _run(action, board=None, **options):
    args = {"action": action, "options": options}
    if board:
        args.update(doc_id=board.doc_id, base_revision=board.revision)
    return WORKER_METHODS["em_pcb_rf"](args)


@pytest.fixture
def routed():
    board = _board(nets=("DP", "DN"))
    _track(board, "DP", (4, 4), (40, 4))
    _track(board, "DN", (4, 5), (40, 5))
    session = ecad_session.open_session(board)
    try:
        yield session
    finally:
        ecad_session.close_session(session.doc_id)


def test_impedance_and_loss(routed):
    single = _run("line", routed, net_or_ref="DP", freq_ghz=2.45)
    assert single["ok"] and single["z0"] > 0, single
    assert single["loss"]["total_db"] > 0
    pair = _run("pair", routed, net_p="DP", net_n="DN", freq_ghz=1.0)
    assert pair["ok"] and pair["z0"] > single["z0"], pair
    assert not _run("pair", routed, net_p="DP", net_n="DP")["ok"]


def test_stale_edits_blocked(routed):
    revision = routed.revision
    for action in ("polish", "place"):
        result = WORKER_METHODS["em_pcb_rf"]({
            "action": action, "options": {"organic": True},
            "doc_id": routed.doc_id, "base_revision": revision - 1})
        assert not result["ok"] and "changed" in result["error"]
    assert ecad_session.get_session(routed.doc_id).revision == revision


@pytest.mark.parametrize("kind", ["patch", "monopole", "ifa", "pifa"])
def test_antenna_actions(kind):
    preview = _run("design", kind=kind, origin_x=15, origin_y=25)
    assert preview["ok"] and preview["geometry"]["origin"] == [15, 25], preview
    estimate = _run("analyze", kind=kind, want_fullwave=False)
    assert estimate["ok"] and estimate["f_res_ghz"] > 0, estimate


def test_no_generic_dispatch_or_implicit_write():
    assert not _run("ecad_save")["ok"]
    assert not _run("design", place=True)["ok"]
    assert not _run("polish", organic=True)["ok"]
