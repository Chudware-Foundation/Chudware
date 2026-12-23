"""Profile interactive reads, edits and retained resources in a private engine.

Run once per build in a new process, with CHUDWARE_LIBCHUDWARE set to the library.
The JSON on stdout includes the loaded library hash, process CPU and wall times,
and snapshots before and after each close. No desktop session is contacted.
"""
from __future__ import annotations

import argparse
from contextlib import contextmanager, ExitStack
import hashlib
import json
import math
import os
from pathlib import Path
import shutil
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from services.aicm_handoff import read_handoff  # noqa: E402
from tools import perf_regression as perf  # noqa: E402


def snapshot(private_temp=None):
    """Distinguish current resident memory from peak and Windows private commit."""
    if sys.platform == "win32":
        result = perf._windows_memory()
    elif sys.platform == "linux":
        result = _linux_memory()
    else:
        return {"peak_rss": perf._peak_rss()}
    try:
        base = private_temp if sys.platform == "linux" else None
        root = Path(base or tempfile.gettempdir()) / "chudware_cpp_docs"
        sizes = [p.stat().st_size for p in root.glob(f"p{os.getpid()}_*.aicm")]
        if private_temp is not None and sys.platform == "linux":
            # Linux files have opaque names. Count them only under our isolated
            # directory, never in a directory shared with a running desktop.
            folder = Path(private_temp) / f"chudware_mesh_{os.geteuid()}"
            sizes.extend(p.stat().st_size for p in folder.glob("*.aicm"))
            folder = Path(private_temp) / "mesh"
            sizes.extend(p.stat().st_size for p in folder.glob("*.aicm"))
        result.update(fallback_files=len(sizes), fallback_bytes=sum(sizes))
    except OSError:
        pass
    return result


@contextmanager
def _fixture_directory():
    with tempfile.TemporaryDirectory(prefix="chudware-resources-") as tmp:
        previous = os.environ.get("TMPDIR")
        state = os.environ.get("CHUDWARE_CELL_STATE")
        try:
            if sys.platform == "linux":
                os.environ["TMPDIR"] = tmp
                # Preserve the private-file transport without writing into a
                # real cell or counting files belonging to other sessions.
                if state:
                    os.environ["CHUDWARE_CELL_STATE"] = tmp
            yield tmp
        finally:
            if sys.platform == "linux":
                if state:
                    os.environ["CHUDWARE_CELL_STATE"] = state
                if previous is None:
                    os.environ.pop("TMPDIR", None)
                else:
                    os.environ["TMPDIR"] = previous


def _linux_status():
    result = {}
    try:
        status = Path("/proc/self/status").read_text(encoding="utf-8", errors="replace")
    except OSError:
        status = ""
        result["peak_rss"] = perf._peak_rss()
    for line in status.splitlines():
        key, _, value = line.partition(":")
        field = {"VmRSS": "rss_bytes", "VmHWM": "peak_rss_bytes",
                 "RssAnon": "anonymous_rss_bytes"}.get(key)
        if field and value.endswith(" kB"):
            result[field] = int(value.split()[0]) * 1024
        if key == "Threads":
            result["threads"] = int(value)
    return result


def _linux_memory():
    result = _linux_status()
    try:
        result["file_descriptors"] = len(os.listdir("/proc/self/fd"))
    except OSError:
        pass
    # POSIX shm has a name after the publisher closes its fd. Count only
    # objects owned by this benchmark process, including field overlays.
    try:
        prefix = f"chudware_p{os.getpid()}_packet_"
        sizes = [p.stat().st_size for p in Path("/dev/shm").glob(prefix + "*")]
        result.update(shm_objects=len(sizes), shm_bytes=sum(sizes))
    except OSError:
        pass
    return result


@contextmanager
def _sample_memory():
    """Sample transient storage that can disappear before the RPC returns."""
    if sys.platform not in ("win32", "linux"):
        yield {"available": False}
        return
    counters = perf._windows_memory if sys.platform == "win32" else _linux_status
    initial = counters()
    keys = ("private_commit_bytes", "rss_bytes", "anonymous_rss_bytes")
    growth = {k: 0 for k in keys if k in initial}
    result = {"interval_ms": 30, "samples": 0, "max_increase": growth,
              "initial": {k: initial[k] for k in growth}}
    stop = threading.Event()

    def sample():
        while True:
            done = stop.wait(result["interval_ms"] / 1000)
            try:
                current = counters()
                for key in growth:
                    growth[key] = max(growth[key], current[key] - initial[key])
                result["samples"] += 1
            except (OSError, KeyError) as exc:
                result["error"] = str(exc)
                return
            if done:
                return

    reader = threading.Thread(target=sample, name="resource-sampler")
    reader.start()
    try:
        yield result
    finally:
        stop.set()
        reader.join()


def run_history(count):
    """Exercise checkpoint storage with independent solids, then edit two of them."""
    if not 3 <= count <= 1024:
        raise ValueError("use 3 to 1024 bodies for the checkpoint workload")
    ops = [{"op": "add_feature", "feature": {"type": "box", "name": f"Box{i}",
            "params": {"at": [12 * i, 0, 0], "length": 10, "width": 9, "height": 2,
                       "mode": "new"}}} for i in range(count)]
    phases = {}

    def measure(label, method, **params):
        with _sample_memory() as memory:
            cpu, wall = time.process_time_ns(), time.perf_counter_ns()
            result = perf._rpc(method, params)
            elapsed = perf._elapsed(wall, cpu)
        phases[label] = {**elapsed, "memory": memory, "after": snapshot(tmp)}
        return result

    def check(result, edits=0):
        perf._validate_build(result, ops)
        if not math.isclose(result["volume"], 180 * count + 360 * edits):
            raise perf.MeasurementError("unexpected history volume", result["volume"])

    with perf._private_engine(), _fixture_directory() as tmp:
        engine = perf._engine_metadata()
        path = Path(tmp) / "history.step+"
        with perf._document(perf._rpc("doc_new", {"kind": "part", "name": "History"})) as doc:
            check(measure("build", "doc_apply_ops", doc_id=doc, ops=ops, with_exact=False))
            for phase in ("save", "repeat_save"):
                saved = measure(phase, "doc_save", doc_id=doc, path=str(path))
                written = saved.get("cache", {}).get("checkpoints", {})
                if not written.get("full_result") or written.get("checkpoints_written") != count:
                    raise perf.MeasurementError("incomplete checkpoint save", written)
        initial = snapshot(tmp)
        opened = measure("open", "doc_open", path=str(path))
        with perf._document(opened) as doc:
            check(opened)
            cache = opened.get("cache", {})
            restored = cache.get("checkpoints", {})
            if (not opened.get("warm") or not opened.get("cache_hit")
                    or not restored.get("restored") or restored.get("checkpoints") != count
                    or not restored.get("full_result") or cache.get("features_executed") != 0):
                raise perf.MeasurementError("incomplete checkpoint restore", cache)
            for edits, (phase, index) in enumerate((("tail", count - 1), ("middle", count // 2)), 1):
                fid = opened["tree"]["features"][index]["id"]
                result = measure(phase, "doc_apply_ops", doc_id=doc, with_exact=False,
                                 ops=[{"op": "edit_feature", "id": fid, "params": {"height": 6}}])
                check(result, edits)
                executed = result["rebuild"]["doc_status"]["features_executed"]
                if executed != 1:
                    raise perf.MeasurementError(f"{phase} edit executed {executed} features")
                phases[phase]["features_executed"] = executed
                del result
        return {"engine": engine, "environment": perf._environment(), "bodies": count,
                "file_bytes": path.stat().st_size, "checkpoints": written, "phases": phases,
                "initial_closed": initial, "final_closed": snapshot(tmp)}


def _check_spacing(spacing):
    if not math.isfinite(spacing) or spacing < 0:
        raise ValueError("thickness spacing must be finite and nonnegative")


def _wall_pair(doc, spacing, tmp):
    result = {}
    for label, threshold in (("first", 2), ("repeat", 3)):
        with _sample_memory() as memory:
            cpu, wall = time.process_time_ns(), time.perf_counter_ns()
            report = perf._rpc("eval_thickness", {
                "doc_id": doc, "resolution": spacing, "min_wall_mm": threshold})
            elapsed = perf._elapsed(wall, cpu)
        basis = report.get("measurement_basis", {})
        if not report.get("aicm_path") or not basis.get("n_vertices"):
            raise perf.MeasurementError("missing wall measurement", report)
        if label == "first":
            result["wall_measurement"] = basis
        elif basis != result["wall_measurement"]:
            raise perf.MeasurementError("threshold changed wall sampling", report)
        result[f"after_{label}_thickness"] = snapshot(tmp)
        # Exclude the verification read from both time and memory sampling.
        uri = report.pop("aicm_path")
        result[f"{label}_thickness"] = {
            **elapsed,
            "memory": memory,
            "mesh_sha256": hashlib.sha256(read_handoff(uri)).hexdigest(),
            "report_sha256": hashlib.sha256(
                json.dumps(report, sort_keys=True).encode()).hexdigest(),
        }
    return result


def run_fresh_walls(spacing):
    """Measure wall analysis before any other operation can refine the mesh."""
    _check_spacing(spacing)
    models = {"holes": [perf._box("Plate", 160, 160, 12), perf._bolt(24, 140, 6)],
              "round": perf._open_part()}
    results = {}
    with perf._private_engine(), _fixture_directory() as tmp:
        engine = perf._engine_metadata()
        for name, ops in models.items():
            new = perf._rpc("doc_new", {"name": name, "kind": "part", "internal": True})
            with perf._document(new) as doc:
                built = perf._rpc("doc_apply_ops", {"doc_id": doc, "ops": ops, "with_exact": False})
                perf._validate_build(built, ops)
                results[name] = _wall_pair(doc, spacing, tmp)
            results[name]["closed"] = snapshot(tmp)
    return {"engine": engine, "environment": perf._environment(), "models": results}


def run_pipe_flow():
    """Time a dense fixed-step solve and two full solves on the same CAD volume."""
    phases = {}
    ops = [{"op": "add_feature", "feature": {"type": "cylinder", "name": "Flow",
            "params": {"radius": perf.cb.dim(5), "height": perf.cb.dim(60)}}}]
    with perf._private_engine(), _fixture_directory() as tmp:
        engine = perf._engine_metadata()
        new = perf._rpc("doc_new", {"name": "Flow", "kind": "part", "internal": True})
        with perf._document(new) as doc:
            built = perf._rpc("doc_apply_ops", {"doc_id": doc, "ops": ops, "with_exact": False})
            perf._validate_build(built, ops)
            for name, re, across, limit in (("dense", 50000, 28, 41),
                                            ("laminar", 30, 12, 0),
                                            ("turbulent", 50000, 12, 0)):
                params = {"doc_id": doc, "cells_across": across, "max_steps": limit,
                          "density_kgm3": 998.21, "viscosity_pas": 1.0016e-3,
                          "mean_velocity_ms": re * 1.0016e-3 / (998.21 * 0.010),
                          "inlet": {"point": [0, 0, -30], "normal": [0, 0, 1]},
                          "outlet": {"point": [0, 0, 30], "normal": [0, 0, -1]}}
                with _sample_memory() as memory:
                    cpu, wall = time.process_time_ns(), time.perf_counter_ns()
                    try:
                        report = perf._rpc("sim_run_pipe_flow", params)
                    except perf.MeasurementError as exc:
                        if not isinstance(exc.detail, dict):
                            raise
                        report = exc.detail
                    elapsed = perf._elapsed(wall, cpu)
                # A solve cut short gives no pressure drop, only its step count.
                if (report.get("reason") != "not_converged" or report.get("steps") != limit
                        if limit else
                        not perf._finite_number(report.get("dp_pa"))
                        or not report.get("pressure_profile")
                        or not perf._finite_number(report.get("steps"), 1)
                        or report.get("converged") is not True):
                    raise perf.MeasurementError(f"incomplete {name} pipe solve", report)
                # Keep the build and worker count separate from the physics hash.
                provenance = report["provenance"]
                provenance.pop("engine_build_id", None)
                threads = provenance.pop("threads")
                phases[name] = {
                    **elapsed, "memory": memory, "threads": threads,
                    "reynolds": re, "cells_across": across, "steps": report["steps"],
                    "converged": report["converged"], "dp_pa": report.get("dp_pa"),
                    "report_sha256": hashlib.sha256(
                        json.dumps(report, sort_keys=True, allow_nan=False).encode()).hexdigest(),
                }
        return {"engine": engine, "environment": perf._environment(),
                "phases": phases, "closed": snapshot(tmp)}


def _plate_ops():
    return perf._open_part() + [{"op": "add_feature", "feature": {
        "type": "point", "name": "Datum",
        "params": {"method": "coordinate", "x": 0, "y": 0, "z": 0}}}]


def _packet_signature(uri):
    data = read_handoff(uri)
    return len(data), hashlib.sha256(data).hexdigest()


def _live_meshes(path, copies, appearances):
    packets, active = {}, {}

    def record(response):
        uri = response.get("tess", {}).get("aicm_path")
        if not uri:
            raise perf.MeasurementError("missing a live mesh")
        signature = _packet_signature(uri)
        if packets.setdefault(uri, signature) != signature:
            raise perf.MeasurementError("a live mesh was overwritten")
        return signature

    with ExitStack() as opened:
        for i in range(copies):
            other = path.with_name(f"plate-{i}.step+")
            shutil.copy2(path, other)
            result = perf._rpc("doc_open", {"path": str(other)})
            doc = opened.enter_context(perf._document(result))
            if doc in active or not result.get("warm"):
                raise perf.MeasurementError("expected a separate warm document")
            active[doc] = record(result)
            datum = result["tree"]["features"][-1]["id"]
            for x in range(1, 4):
                op = ({"op": "set_appearance", "id": "b1", "color": [(3 * i + x) / 100, .4, .7]}
                      if appearances else
                      {"op": "edit_feature", "id": datum, "params": {"x": x + i}})
                edited = perf._rpc("doc_apply_ops", {"doc_id": doc, "ops": [op], "with_exact": False})
                if edited["volume"] != result["volume"]:
                    raise perf.MeasurementError("a display-only edit changed the volume")
                active[doc] = record(edited)
        live = snapshot(path.parent)
        for doc, expected in active.items():
            if record(perf._rpc("doc_activate", {"doc_id": doc, "with_exact": False})) != expected:
                raise perf.MeasurementError("reactivation returned the wrong mesh")
        for uri, expected in packets.items():
            if _packet_signature(uri) != expected:
                raise perf.MeasurementError("a previous revision no longer matches")
        unique = set(packets.values())
        if len(unique) != (3 * copies + 1 if appearances else 1):
            raise perf.MeasurementError("unexpected number of mesh variants", len(unique))
        mapped = [n for uri, (n, _) in packets.items() if uri.startswith("aicm-shm:")]
    return {"live": live, "closed": snapshot(path.parent), "revisions": 4 * copies,
            "publications": len(packets), "distinct_meshes": len(unique),
            "distinct_bytes": sum(n for n, _ in unique), "mappings": len(mapped),
            "mapped_payload_bytes": sum(mapped)}


def _saved_plate(tmp):
    path = Path(tmp) / "plate.step+"
    ops = _plate_ops()
    with perf._document(perf._rpc("doc_new", {"kind": "part", "name": "Plate"})) as doc:
        built = perf._rpc("doc_apply_ops", {"doc_id": doc, "ops": ops, "with_exact": False})
        perf._validate_build(built, ops)
        if not perf._rpc("doc_save", {"doc_id": doc, "path": str(path)})["cache"]["written"]:
            raise perf.MeasurementError("plate has no saved display cache")
    return path


def run_assembly(copies):
    """Move just the middle instance, then explode, collapse and reopen."""
    if not 2 <= copies <= 32:
        raise ValueError("use 2 to 32 plate instances for the assembly workload")
    phases = {}

    def pose(i, dx=0):
        return [1, 0, 0, (i % 20) * 170 + dx, 0, 1, 0, (i // 20) * 170,
                0, 0, 1, i % 3, 0, 0, 0, 1]

    def measure(label, method, **params):
        with _sample_memory() as memory:
            cpu, wall = time.process_time_ns(), time.perf_counter_ns()
            result = perf._rpc(method, params)
            elapsed = perf._elapsed(wall, cpu)
        phases[label] = {**elapsed, "memory": memory, "after": snapshot(tmp)}
        return result

    def check_display(label, result, expected=None):
        mesh = result.get("tess", {})
        if (len(mesh.get("bodies", [])) != copies or not mesh.get("aicm_path")
                or not result.get("rebuild", {}).get("converged", True)):
            raise perf.MeasurementError(f"incomplete assembly display after {label}")
        size, digest = _packet_signature(mesh["aicm_path"])
        if not size or (expected is not None and digest != expected):
            raise perf.MeasurementError(f"assembly mesh changed after {label}")
        phases[label].update(mesh_bytes=size, mesh_sha256=digest)
        return digest

    with perf._private_engine(), _fixture_directory() as tmp:
        part = _saved_plate(tmp)
        path = Path(tmp) / "assembly.step+"
        initial = snapshot(tmp)
        ops = [{"op": "asm_insert_component", "source": {"path": str(part)},
                "transform": pose(i), "fixed": True} for i in range(copies)]
        with perf._document(perf._rpc("doc_new", {"kind": "assembly", "name": "Plates"})) as doc:
            built = measure("build", "doc_apply_ops", doc_id=doc, ops=ops, with_exact=False)
            first = check_display("build", built)
            middle = copies // 2
            component = built["tree"]["components"][middle]["id"]
            del built
            measure("sources", "asm_source_status", doc_id=doc)
            for op in ("doc_activate", "doc_solve_mates", "doc_rebuild"):
                for i in range(3):
                    name = f"{op}_{i + 1}"
                    check_display(name, measure(name, op, doc_id=doc), first)
            seen = {first}
            for dx in range(1, 6):
                edit = {"op": "asm_edit_component", "id": component,
                        "transform": pose(middle, dx), "fixed": True}
                label = f"edit_{dx}"
                moved = check_display(label, measure(label, "doc_apply_ops", doc_id=doc,
                                                       ops=[edit], with_exact=False))
                if moved in seen:
                    raise perf.MeasurementError(f"stale assembly mesh after {label}")
                seen.add(moved)
            for label, active in (("explode", True), ("collapse", False)):
                displayed = measure(label, "doc_set_explode_state", doc_id=doc,
                                    active=active, factor=0.5)
                check_display(label, displayed, None if active else moved)
            measure("save", "doc_save", doc_id=doc, path=str(path))
        closed = snapshot(tmp)
        opened = measure("reopen", "doc_open", path=str(path))
        recovery = path.with_name("recovery.step+")
        with perf._document(opened) as doc:
            check_display("reopen", opened, moved)
            # A recovery snapshot must still have its original display when
            # a subsequent solve retires the live session's archive entries.
            measure("recovery", "doc_save", doc_id=doc, path=str(recovery), preserve_path=True)
            solved = measure("solve_after_open", "doc_solve_mates", doc_id=doc)
            check_display("solve_after_open", solved, moved)
            edit = {"op": "asm_edit_component", "id": component,
                    "transform": pose(middle, 6), "fixed": True}
            changed = measure("move_after_open", "doc_apply_ops", doc_id=doc,
                              ops=[edit], with_exact=False)
            if check_display("move_after_open", changed) in seen:
                raise perf.MeasurementError("stale mesh after an edit on a reopened assembly")
        backup = measure("restore", "doc_open", path=str(recovery))
        with perf._document(backup):
            check_display("restore", backup, moved)
            phases["restore"]["cache_hit"] = backup.get("cache_hit", False)
        return {"engine": perf._engine_metadata(), "environment": perf._environment(),
                "copies": copies, "initial_closed": initial, "phases": phases,
                "closed": closed, "final_closed": snapshot(tmp)}


def run_live_copies(copies):
    """Keep four revisions per document, first with identical meshes, then with distinct colors."""
    if not 1 <= copies <= 32:
        raise ValueError("use 1 to 32 live copies for the appearance workload")
    with perf._private_engine(), _fixture_directory() as tmp:
        path = _saved_plate(tmp)
        return {"engine": perf._engine_metadata(), "environment": perf._environment(),
                "copies": copies, "initial_closed": snapshot(tmp),
                "datum": _live_meshes(path, copies, False),
                "appearance": _live_meshes(path, copies, True)}


def run_kicad_catalog():
    """Compare catalog searches in a fresh process with the same installed KiCad tables."""
    phases = {}

    def measure(label, kind, query, limit=12, resolve=False):
        params = {"query": query, "limit": limit, "resolve": resolve}
        with _sample_memory() as memory:
            cpu, wall = time.process_time_ns(), time.perf_counter_ns()
            result = perf._rpc(f"ecad_{kind}", params)
            elapsed = perf._elapsed(wall, cpu)
        rows = result.get(kind)
        if (not isinstance(rows, list) or result.get("count") != len(rows)
                or (limit and len(rows) > limit) or (resolve and len(rows) != 1)):
            raise perf.MeasurementError(f"invalid {label} result count")
        if "total" in result and not limit and result["total"] != len(rows):
            raise perf.MeasurementError(f"incomplete {label} catalog")
        after = snapshot(tmp)
        # Compare complete results, including ordering and resolved geometry.
        # Hash outside the timed region without retaining full catalogs.
        digest = hashlib.sha256()
        for block in json.JSONEncoder(sort_keys=True, separators=(",", ":")).iterencode(result):
            digest.update(block.encode())
        phases[label] = {**elapsed, "count": len(rows), "sha256": digest.hexdigest(),
                         "memory": memory, "after": after}
        return phases[label]["sha256"]

    with perf._private_engine(), _fixture_directory() as tmp:
        engine = perf._engine_metadata()
        tables = perf._rpc("ecad_kicad_libraries", {})
        counts = {key: len(tables.get(key, ())) for key in ("symbol", "footprint")}
        if not all(counts.values()):
            raise perf.MeasurementError("install or select KiCad symbol and footprint libraries")
        initial = snapshot(tmp)
        for kind, query in (("symbols", "resistor"), ("footprints", "R_0603_1608Metric")):
            first = measure(f"{kind}.first", kind, query)
            for i in range(3):
                if measure(f"{kind}.repeat{i + 1}", kind, query) != first:
                    raise perf.MeasurementError(f"{kind} results changed between reads")
        first = measure("resolve.first", "symbols", "Device:R", 1, True)
        measure("resolve.other", "symbols", "power:GND", 1, True)
        if measure("resolve.repeat", "symbols", "Device:R", 1, True) != first:
            raise perf.MeasurementError("symbol definition changed between reads")
        measure("symbols.all", "symbols", "", 0)
        measure("footprints.all", "footprints", "", 0)
        return {"engine": engine, "environment": perf._environment(), "libraries": counts,
                "initial": initial, "phases": phases, "end": snapshot(tmp)}


def run(cycles, reads, thickness_mm=None):
    if cycles < 1 or reads < 2:
        raise ValueError("use at least one cycle and two reads")
    if thickness_mm is not None:
        _check_spacing(thickness_mm)
    ops = _plate_ops()
    timings, snapshots = {}, []

    def measure(label, method, **params):
        cpu, wall = time.process_time_ns(), time.perf_counter_ns()
        response = perf._rpc(method, params)
        timings.setdefault(label, []).append(perf._elapsed(wall, cpu))
        return response

    with perf._private_engine(), _fixture_directory() as tmp:
        engine = perf._engine_metadata()
        path = str(Path(tmp) / "plate.step+")
        with perf._document(perf._rpc("doc_new", {"kind": "part", "name": "Plate"})) as doc:
            built = measure("build", "doc_apply_ops", doc_id=doc, ops=ops, with_exact=False)
            perf._validate_build(built, ops)
            saved = perf._rpc("doc_save", {"doc_id": doc, "path": path})
            if not saved.get("cache", {}).get("written"):
                raise perf.MeasurementError("failed to persist the fixture cache", saved)
        initial = snapshot(tmp)
        for _ in range(cycles):
            opened = measure("open", "doc_open", path=path)
            with perf._document(opened) as doc:
                perf._validate_build(opened, ops)
                if (not opened.get("cache_hit") or not opened.get("warm")
                        or opened.get("cache", {}).get("features_executed") != 0):
                    raise perf.MeasurementError("expected a warm reopen", opened)
                cycle = {"open": snapshot(tmp)}
                for i in range(reads):
                    def read(method, **params):
                        prefix = "first" if i == 0 else "repeat"
                        return measure(f"{prefix}.{method}", method, doc_id=doc, **params)

                    if not read("doc_activate", with_exact=False).get("tess", {}).get("aicm_path"):
                        raise perf.MeasurementError("missing activated mesh")
                    if not read("doc_bbox").get("size") or not read("eval_mass").get("mass_g"):
                        raise perf.MeasurementError("missing geometric measurement")
                    query = {"of": "face", "side": "top" if i % 2 else "bottom"}
                    if not read("doc_query", query=query).get("matches"):
                        raise perf.MeasurementError("no face on requested side")
                    if not read("eval_draft", pull=[i / reads, 0, 1]).get("aicm_path"):
                        raise perf.MeasurementError("missing scalar overlay")
                cycle["after_reads"] = snapshot(tmp)
                if thickness_mm is not None:
                    cycle.update(_wall_pair(doc, thickness_mm, tmp))
                    for label in ("first", "repeat"):
                        timings.setdefault(f"{label}.eval_thickness", []).append(
                            cycle[f"{label}_thickness"])
                feature = opened["tree"]["features"][-1]["id"]
                edited = measure("edit", "doc_apply_ops", doc_id=doc, with_exact=False,
                                 ops=[{"op": "edit_feature", "id": feature, "params": {"x": 1}}])
                perf._validate_build(edited, ops)
                if edited["volume"] != opened["volume"]:
                    raise perf.MeasurementError("a datum edit changed the part volume", edited)
                cycle["after_edit"] = snapshot(tmp)
            cycle["closed"] = snapshot(tmp)
            snapshots.append(cycle)
    results = {}
    for name, samples in timings.items():
        results[name] = {"n": len(samples), **perf._summary([s["wall_ms"] for s in samples]),
                         "process_cpu_ms": sum(s["cpu_ms"] for s in samples)}
    return {"engine": engine, "environment": perf._environment(), "reads_per_cycle": reads,
            "timings": results, "initial_closed": initial, "cycles": snapshots}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cycles", type=int, help="plate open/edit/close cycles (default 6)")
    parser.add_argument("--reads", type=int, help="plate reads per cycle (default 8)")
    parser.add_argument("--thickness-mm", type=float, metavar="SPACING",
                        help="also measure two wall thresholds at this spacing (0 for auto)")
    workloads = parser.add_mutually_exclusive_group()
    workloads.add_argument("--checkpoint-bodies", type=int, metavar="COUNT",
                           help="run a history save/open/edit workload with 3 to 1024 boxes")
    workloads.add_argument("--fresh-wall-mm", type=float, metavar="SPACING",
                           help="measure wall thickness on two newly built plates (0 for auto)")
    workloads.add_argument("--assembly-copies", type=int, metavar="COUNT",
                           help="move and reopen an assembly of 2 to 32 detailed plates")
    workloads.add_argument("--live-copies", type=int, metavar="COUNT",
                           help="verify four live revisions in each of 1 to 32 open copies")
    workloads.add_argument("--kicad-catalog", action="store_true",
                           help="measure installed KiCad searches, full catalogs and symbol lookups")
    workloads.add_argument("--pipe-flow", action="store_true",
                           help="measure a dense pipe and two fully converged flow simulations")
    args = parser.parse_args()
    if args.kicad_catalog or args.pipe_flow or any(v is not None for v in (
            args.checkpoint_bodies, args.fresh_wall_mm, args.live_copies, args.assembly_copies)):
        if any(v is not None for v in (args.cycles, args.reads, args.thickness_mm)):
            parser.error("open/edit cycle options do not apply to this workload")
        if args.kicad_catalog:
            report = run_kicad_catalog()
        elif args.pipe_flow:
            report = run_pipe_flow()
        elif args.assembly_copies is not None:
            report = run_assembly(args.assembly_copies)
        elif args.live_copies is not None:
            report = run_live_copies(args.live_copies)
        elif args.checkpoint_bodies is not None:
            report = run_history(args.checkpoint_bodies)
        else:
            report = run_fresh_walls(args.fresh_wall_mm)
    else:
        report = run(6 if args.cycles is None else args.cycles,
                     8 if args.reads is None else args.reads, args.thickness_mm)
    print(json.dumps(report, indent=2, allow_nan=False))
