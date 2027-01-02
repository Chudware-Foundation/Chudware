"""services/worker_main.py — the services-side stdio JSON-RPC worker.

This is the Python worker that survives the engine_oracle/ deletion: every ENGINE method
(doc/sketch/sim/ecad/cam/sourcing/hydraulic/piping/structural/firmware/parts-placement)
runs in the C++ core (libchudware) and is routed there by services/worker/worker_client.cpp;
what remains here are the services-side orchestration surfaces that legitimately stay
Python:

  run_model (build123d script execution — needs an interpreter by nature),
  editable prompts, the persistent Omp agent host and its private control lane,
  vendor-parts registry, deliverables, parts hub FTS, agent GUI seams, reveng,
  dag steering, subagent RPC, PLM vault, EM (on hold), multi-physics seam,
  manufacturing printer adapters.

The agent GUI seams and subagent RPC tables are REQUIRED: if either cannot import, the
worker fails at startup instead of answering every agent method "unknown method"
(which the GUI reads as "feature absent"). The other service tables are optional and
log a warning when their dependencies are missing.

Protocol: newline-delimited JSON-RPC on stdio (protocol 2 — contracts/worker_rpc.md).
The hostd worker bridge (core/hostd/worker_bridge.cpp) spawns this module for
engine-unknown methods.
"""

from __future__ import annotations

import importlib
import json
import os
import logging
import signal
import sys
import threading
import time
import traceback
from collections.abc import Callable

log = logging.getLogger("chudware.worker")
EmitFn = Callable[[dict], None]

_STDOUT_LOCK = threading.Lock()
_CONTROL_SERVER = None

from services import paths  # type: ignore  # re-homed from engine_oracle/paths.py
from services.agent.request_context import bind_context, cell_path, control_delegate, in_cell
from services.windows_process import sync_std_handle


def _ping(_params: dict, _emit_event: EmitFn) -> dict:
    # Read the version from the installed metadata: importing build123d (OCP, numpy, ...)
    # took 2 s of a 3 s worker start, and hostd's first worker answers a ping before any
    # other lane may start. A build without the metadata falls back to the import.
    from importlib import metadata

    try:
        ver = metadata.version("build123d")
    except metadata.PackageNotFoundError:
        try:
            import build123d

            ver = getattr(build123d, "__version__", "?")
        except Exception:  # noqa: BLE001
            ver = None
    return {"pong": True, "build123d": ver, "protocol": 2}


def _run_model(params: dict, _emit_event: EmitFn) -> dict:
    from dataclasses import asdict

    from services.kernel_exec import run_code_multi

    code = params["code"]
    name = params.get("name", "model")
    out_dir = paths.model_dir(name)
    res = run_code_multi(code, out_dir, name)
    return asdict(res)


def _list_editable_prompts(_params: dict, _emit_event=None):
    """Settings → AI → Prompts: YAML mission role prompts and their overrides."""
    try:
        from services.agent.roles import list_editable_prompts

        return list_editable_prompts()
    except Exception as exc:  # noqa: BLE001
        return {"ok": False, "error": str(exc)}


def _worker_control_info(_params: dict, _emit_event: EmitFn) -> dict:
    server = _CONTROL_SERVER
    if server is None:
        raise RuntimeError("worker control server is not running")
    return server.info()


def _worker_activity(_params: dict, _emit_event: EmitFn) -> dict:
    from services.worker_activity import snapshot

    return snapshot()


def _normalize_face_query(params: dict, _emit_event: EmitFn) -> dict:
    """Pure shared grammar normalization; document resolution stays in the caller's engine."""
    from services.mcp.cad_common import _SID_RE, _as_face_query, _parse_inspect_target

    query = params["query"]
    if isinstance(query, str) and _SID_RE.fullmatch(query.strip()):
        return {"query": {"of": "face"}, "sid": _parse_inspect_target(query)["sid"]}
    return {"query": _as_face_query(query)}


_METHODS = {
    "ping": _ping,
    "run_model": _run_model,
    "list_editable_prompts": _list_editable_prompts,
    "worker_control_info": _worker_control_info,
    "worker_activity": _worker_activity,
    "worker_normalize_face_query": _normalize_face_query,
}

_STRUCTURED_ERROR_METHODS: set[str] = set()

# Calls that leave large freed heaps behind; the worker trims them once the reply is out.
_RELEASE_MEMORY_AFTER = frozenset({"agent_admin_turn"})


def _register(
    label: str,
    import_path: str,
    attr: str,
    *,
    structured: bool = False,
    required: bool = False,
) -> None:
    """Merge one module's WORKER_METHODS-style table into the dispatch table.

    A required table that cannot import raises, failing worker startup visibly; an
    optional one logs a warning and leaves its methods unregistered.
    """
    try:
        table = getattr(importlib.import_module(import_path), attr)
    except Exception as exc:  # noqa: BLE001 — optional service tables degrade
        if required:
            raise RuntimeError(
                f"required worker table {label!r} failed to load from {import_path}: "
                f"{type(exc).__name__}: {exc}"
            ) from exc
        log.warning("%s unavailable — its worker methods not registered: %s", label, exc)
        return
    _METHODS.update(table)
    if structured:
        _STRUCTURED_ERROR_METHODS.update(table.keys())


# ---- Supplier/vendor parts cache (registry only; insert runs in the C++ core) ----
_register("vendor_parts", "services.parts.vendor_parts", "WORKER_METHODS", structured=True)
_register("saved_parts", "services.parts.saved_parts", "WORKER_METHODS", structured=True)

# ---- Deliverables ----
_register("deliverables", "services.deliverables.worker_rpc", "WORKER_METHODS")

# ---- Parts hub FTS + GUI seams ----
_register("parts", "services.parts.worker_rpc", "WORKER_METHODS")

# ---- Agent GUI seams (subscription/session/skills/triggers/role_models/bench) ----
_register("agent_gui", "services.agent.worker_rpc", "WORKER_METHODS", required=True)

# ---- Reverse engineering ----
_register("reveng", "services.reveng.worker_rpc", "REVENG_WORKER_METHODS")

# ---- DAG steering ----
_register("dag", "services.dag.worker_rpc", "WORKER_METHODS")

# ---- Subagent RPC ----
_register("subagent", "services.agent.subagent_rpc", "WORKER_METHODS", required=True)

# ---- PLM vault ----
_register("plm", "services.plm.worker_rpc", "WORKER_METHODS")

# ---- EM (on hold — moved, not worked) ----
_register("em", "services.sim.em.worker_rpc", "WORKER_METHODS")

# ---- Multi-physics seam ----
_register("multiphysics", "services.sim.multiphysics_rpc", "WORKER_METHODS")
_register("topology", "services.sim.topology_worker_rpc", "WORKER_METHODS")
_register("piping_fitting_cfd", "services.piping.worker_rpc", "WORKER_METHODS")

# ---- Manufacturing printer adapters (Moonraker / OctoPrint / PrusaLink) ----
# HTTP+WebSocket clients live in Python; the hostd manufacturing lane stays the sole
# owner of device claims, approval validation, durable seq and events.
_register(
    "mfg_printers",
    "services.manufacturing.printers.worker_rpc",
    "WORKER_METHODS",
    structured=True,
)


def _emit(obj: dict) -> None:
    # Backstop: a tool result carrying a non-JSON object (e.g. fastmcp Image)
    # must never destroy an otherwise-completed turn at the RPC boundary.
    # Producers normalise first (agent_turn._json_safe_result); this catches
    # anything that slips through by stringifying the offender.
    try:
        payload = json.dumps(obj)
    except TypeError:
        payload = json.dumps(obj, default=str)
    with _STDOUT_LOCK:
        sys.stdout.write(payload + "\n")
        sys.stdout.flush()


def _request_stream():
    """The stream ``serve`` reads requests from.

    On Windows a pending read on the standard-input pipe holds every other use of that
    pipe until the next request arrives, and loading a DLL that initialises its own C
    runtime (numpy's BLAS is the first one the tool registry imports) queries the standard
    handles. A background thread doing such an import therefore stood still for as long as
    the worker was idle: the start-up prompt warm made no progress until the first message
    arrived to pay for it. Read the pipe through a private descriptor and leave standard
    input on NUL, which also keeps child processes off the request pipe.
    """
    if os.name != "nt":
        return sys.stdin
    try:
        if sys.stdin.fileno() != 0:
            return sys.stdin
        private = os.dup(0)
        nul = os.open(os.devnull, os.O_RDONLY)
        try:
            os.dup2(nul, 0)
            sync_std_handle(0)
        finally:
            os.close(nul)
    except (AttributeError, OSError, ValueError):  # no descriptor behind it (a test's stream)
        return sys.stdin
    return open(private, encoding=sys.stdin.encoding, errors=sys.stdin.errors)


def _warm_prompt_cache() -> None:
    """Pre-compose the system prompt on a background thread at worker start.

    Composition costs ~1.9 s in a cold process (dominated by importing the tool
    registry to render every allowed tool's schema), and that cost used to land
    on the user's FIRST message in a new session. Doing it here moves it onto
    worker startup, where nobody is waiting. Best-effort by construction: a
    failure here must never stop the worker from serving.
    """
    try:
        from services.agent.prompt_cache import warm

        warm(background=True)
    except Exception as exc:  # noqa: BLE001
        log.debug("prompt cache warm skipped: %s", exc)


def _warm_omp_service() -> None:
    """Warm the shared OMP catalog/auth service off the worker request lane.

    Project memory uses separately scoped runtimes.
    """
    def run() -> None:
        try:
            from services.agent.omp_host import get_default_omp_host

            get_default_omp_host().warm_service()
        except Exception as exc:  # noqa: BLE001
            log.debug("omp service warm skipped: %s", exc)

    threading.Thread(target=run, name="omp-service-warm", daemon=True).start()


def _release_freed_memory() -> None:
    try:
        from services.agent.worker_memory import release_freed_memory

        release_freed_memory()
    except Exception as exc:  # noqa: BLE001 — trimming is an optimisation only
        log.debug("heap trim skipped: %s", exc)


def _loaded(module: str) -> bool:
    """Whether a stop has anything to do in ``module``.

    A module that was never loaded owns no process and no unfinished work. Loading it only to
    stop it took over a second on a busy PC, and hostd ends the worker 2 s after its input closes.
    """
    return module in sys.modules


def _drain_box_mirror_on_exit() -> None:
    """Flush whatever the background Box drain has not finished, briefly.

    The turn path only STARTS a drain (see cad_common.save_touched_docs), so this is
    where an in-flight mirror gets a last bounded window. The spool is durable: work
    that does not fit stays queued for the next drain.
    """
    if not _loaded("services.plm.box_mirror"):
        return
    try:
        from services.plm import box_mirror

        if box_mirror.is_enabled() and box_mirror.status()["pending"]:
            box_mirror.drain(block=True, budget_s=10.0)
    except Exception as exc:  # noqa: BLE001 — shutdown is best-effort
        log.debug("box mirror exit drain skipped: %s", exc)


def _invoke_omp_control(action: str, params: dict) -> dict:
    from services.agent.worker_rpc import omp_control

    return omp_control(action, params, private=True)


def dispatch_request(req: dict, emit_event: EmitFn) -> object:
    """Bind only the hostd envelope, never caller-provided identity parameters."""
    with bind_context(req.get("ctx")):
        method = req["method"]
        control_delegate("cancel" if method in {
            "agent_cancel", "reveng_cancel_splat"} else method)
        params = dict(req.get("params") or {})
        if in_cell() and ("control_delegate" in req or "control_delegate" in params):
            raise ValueError("forbidden_right")
        if in_cell() and method in {"vendor_part_register_local_cad", "vendor_part_scan_library",
                                    "parts_saved_describe", "parts_saved_save"}:
            for key in ("cad_path", "folder", "artifact_path"):
                if params.get(key):
                    params[key] = str(cell_path(params[key]))
        return _METHODS[method](params, emit_event)


def _shutdown_omp() -> None:
    if not _loaded("services.agent.worker_rpc"):
        return
    try:
        from services.agent.worker_rpc import omp_shutdown

        omp_shutdown()
    except Exception as exc:  # noqa: BLE001 — shutdown is best-effort
        log.error("Omp shutdown failed: %s", type(exc).__name__)


def _shutdown_bench() -> None:
    if not _loaded("services.agent.worker_rpc"):
        return
    try:
        from services.agent.worker_rpc import _shutdown_bench as stop_bench

        stop_bench()
    except Exception as exc:  # noqa: BLE001 — shutdown must continue
        log.error("Bench shutdown failed: %s", type(exc).__name__)


def _reconcile_bench() -> None:
    try:
        from services.agent.worker_rpc import _read_status

        _read_status()
    except Exception as exc:  # noqa: BLE001 — worker still serves without bench
        log.error("Bench recovery failed: %s", type(exc).__name__)


def serve() -> None:
    # Hostd gives each worker one process-local role. Unflagged desktop,
    # standalone and compiled launches retain the original full lifecycle.
    # "service" answers the session-free provider/auth/assignment/subscription/skills calls
    # while the agent lane is held by a turn: no turns, no control endpoint, no bench, no
    # prompt-cache warm — only the shared OMP auth/catalog service process.
    lane = os.environ.get("CHUDWARE_HOSTD_WORKER_LANE", "")
    if lane not in ("", "agent", "agent-turn", "general", "service"):
        raise ValueError("invalid hostd worker lane")
    agent_services = lane != "general"
    bench_services = lane in ("", "agent") and not in_cell()
    if in_cell():
        from services.agent.request_context import process_owner_key
        process_owner_key()
    else:
        from services.agent.config import protect_saved_secrets
        protect_saved_secrets()
    global _CONTROL_SERVER
    if agent_services and lane != "service":
        from services.agent.omp_control import ControlServer

        control = ControlServer(_invoke_omp_control, paths.RUNTIME).start()
    else:
        control = None
    _CONTROL_SERVER = control
    shutdown_lock = threading.RLock()
    shutdown_complete = False

    def stop_services() -> None:
        nonlocal shutdown_complete
        with shutdown_lock:
            if shutdown_complete:
                return
            shutdown_complete = True
        try:
            if control is not None:
                control.stop()
        finally:
            if bench_services:
                _shutdown_bench()
            try:
                if _loaded("services.reveng.gaussian_jobs"):
                    from services.reveng.gaussian_jobs import shutdown as shutdown_gaussian_jobs
                    shutdown_gaussian_jobs()
            except Exception as exc:
                log.error("Gaussian shutdown failed: %s", type(exc).__name__)
            finally:
                try:
                    if agent_services:
                        _shutdown_omp()
                finally:
                    _drain_box_mirror_on_exit()

    old_handlers: dict[int, object] = {}
    if threading.current_thread() is threading.main_thread():
        handled_signals = [signal.SIGINT, signal.SIGTERM]
        if hasattr(signal, "SIGHUP"):
            handled_signals.append(signal.SIGHUP)

        def on_signal(signum, _frame) -> None:
            stop_services()
            raise SystemExit(128 + signum)

        for signum in handled_signals:
            old_handlers[signum] = signal.getsignal(signum)
            signal.signal(signum, on_signal)

    try:
        # Not through logging: only a worker that has loaded the MCP server has a handler for INFO.
        if sys.stderr:
            print(f"{time.strftime('%Y-%m-%d %H:%M:%S')} worker ready (runtime={paths.RUNTIME}, "
                  f"lane={lane or 'standalone'})", file=sys.stderr, flush=True)
        if agent_services:
            if bench_services:
                _reconcile_bench()
            if lane != "service":
                _warm_prompt_cache()
                if not in_cell():
                    from services.agent.project_memory import watch_unsaved

                    watch_unsaved()
            # Only the process that answers the OMP auth/catalog calls needs the shared service
            # process: hostd sends those to "service", so turn workers never touch it. Nor
            # does the GUI's own worker when the GUI runs on hostd (it pins
            # CHUDWARE_ENGINE_DAEMON=1 then and routes every agent call to hostd): a second
            # omp there would only compete with hostd's for the first launch.
            gui_on_hostd = lane == "" and os.environ.get("CHUDWARE_ENGINE_DAEMON") == "1"
            if lane in ("", "service") and not gui_on_hostd and not in_cell():
                _warm_omp_service()
        for line in _request_stream():
            line = line.strip()
            if not line:
                continue
            try:
                req = json.loads(line)
            except Exception as e:  # noqa: BLE001
                _emit({"id": None, "ok": False, "error": f"bad json: {e}"})
                continue
            rid = req.get("id")
            method = req.get("method")
            if method == "shutdown":
                _emit({"id": rid, "ok": True, "result": {"bye": True}})
                break
            fn = _METHODS.get(method)
            if fn is None:
                _emit({"id": rid, "ok": False, "error": f"unknown method: {method}"})
                continue

            # Stdio dispatch deliberately remains serialized. The private control
            # listener is the only concurrent path while an agent turn is blocked.
            def emit_event(data: dict, _rid=rid) -> None:
                _emit({"id": _rid, "event": data.get("kind", "event"), "data": data})

            try:
                result = dispatch_request(req, emit_event)
                _emit({"id": rid, "ok": True, "result": result})
            except Exception as e:  # noqa: BLE001
                if str(e).strip("'") in {"not_found", "cell_refused", "forbidden_right", "credential_isolation_unsupported"}:
                    code = str(e).strip("'")
                    _emit({"id": rid, "ok": False, "error": {"code": code, "message": code}})
                    continue
                log.error("method %s failed: %s\n%s", method, e, traceback.format_exc())
                if method in _STRUCTURED_ERROR_METHODS:
                    to_env = getattr(e, "to_envelope", None)
                    if callable(to_env):
                        _emit({"id": rid, "ok": False, "error": to_env()})
                    else:
                        _emit(
                            {
                                "id": rid,
                                "ok": False,
                                "error": {
                                    "code": "internal",
                                    "message": f"{type(e).__name__}: {e}",
                                    "detail": {"traceback": traceback.format_exc()},
                                },
                            }
                        )
                else:
                    _emit(
                        {
                            "id": rid,
                            "ok": False,
                            "error": f"{type(e).__name__}: {e}\n\n{traceback.format_exc()}",
                        }
                    )
            # A refused call (the `continue` above) leaves nothing worth trimming.
            if method in _RELEASE_MEMORY_AFTER:
                _release_freed_memory()
    finally:
        _CONTROL_SERVER = None
        stop_services()
        for signum, old_handler in old_handlers.items():
            signal.signal(signum, old_handler)


if __name__ == "__main__":
    from services.net import tls

    tls.install()
    serve()
