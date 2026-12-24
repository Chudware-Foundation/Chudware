import time

from services.agent.job_notices import JobNotices


def _notices(states):
    sent = []
    return sent, JobNotices(sent.append, states.get, poll_s=0.01, quiet_s=0.05)


def _until(check, seconds=3.0):
    end = time.monotonic() + seconds
    while not check() and time.monotonic() < end:
        time.sleep(0.01)
    return check()


def test_a_finished_background_job_is_announced_once():
    states = {}
    sent, notices = _notices(states)
    notices.observe("run_fea_static", {}, {"ok": True, "job_id": "j1", "status": "running"})
    time.sleep(0.1)
    assert sent == []
    states["j1"] = "done"
    assert _until(lambda: sent)
    time.sleep(0.1)
    notices.close()
    assert len(sent) == 1 and "j1" in sent[0] and "run_fea_static" in sent[0], sent


def test_a_result_the_agent_already_read_is_not_announced():
    states = {}
    sent, notices = _notices(states)
    notices.observe("run_fea_static", {}, {"job_id": "j1", "status": "running"})
    notices.observe("wait_job", {"job_id": "j1"}, {"status": "running", "still_running": True})
    states["j1"] = "done"
    notices.observe("wait_job", {"job_id": "j1"}, {"status": "done", "result": {}})
    time.sleep(0.2)
    notices.close()
    assert sent == []


def test_nothing_is_sent_after_the_turn_ends():
    states = {"j1": "done"}
    sent, notices = _notices(states)
    notices.observe("run_fea_static", {}, {"job_id": "j1", "status": "running"})
    notices.close()
    time.sleep(0.2)
    assert sent == []


def test_the_main_agents_jobs_are_watched_and_a_sub_agents_are_not():
    # The runtime names every caller, the main agent included: only a parent marks a sub-agent.
    import json

    from services.agent.omp_tools import HostToolBinding, _dispatch_host_tool
    from services.agent.test_omp_tools import _Policy

    seen = []

    class Watch:
        def observe(self, tool, args, reply):
            seen.append((tool, reply["job_id"]))

    def dispatch(job, **caller):
        binding = HostToolBinding(
            "run_probe", "Probe", {"type": "object", "properties": {}},
            handler=lambda **_: json.dumps({"ok": True, "job_id": job, "status": "running"}),
            context={"policy_registry": _Policy(), "job_notices": Watch()})
        _dispatch_host_tool(binding, {}, None, None, **caller)

    dispatch("j1", agent_id="Main", parent_agent_id=None)
    dispatch("j2", agent_id="Helper", parent_agent_id="Main")
    assert seen == [("run_probe", "j1")]


def test_a_job_the_agent_stopped_itself_is_not_announced():
    states = {}
    sent, notices = _notices(states)
    notices.observe("run_fea_static", {}, {"job_id": "j1", "status": "running"})
    states["j1"] = "cancelled"
    notices.observe("sim_cancel", {"job_id": "j1"}, {"ok": True, "job_id": "j1", "state": "cancelled"})
    time.sleep(0.2)
    notices.close()
    assert sent == []


def test_a_job_that_would_not_stop_is_still_announced():
    states = {}
    sent, notices = _notices(states)
    notices.observe("run_fea_static", {}, {"job_id": "j1", "status": "running"})
    notices.observe("sim_cancel", {"job_id": "j1"}, {"ok": False, "job_id": "j1", "state": "running"})
    states["j1"] = "done"
    assert _until(lambda: sent)
    notices.close()
    assert "j1" in sent[0]
