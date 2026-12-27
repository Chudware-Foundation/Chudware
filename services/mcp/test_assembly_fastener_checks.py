"""Fastener discovery and geometry screens, including isolated engine-backed assembly."""
from __future__ import annotations

import json
import math
import random
import uuid

import pytest

from services.mcp import assembly_fastener_checks as fasteners
from services.mcp import core_bridge as cb
from services.mcp.interface_check_tools import _cross


class Tools:
    def __init__(self):
        self.functions = {}

    def tool(self):
        def register(fn):
            self.functions[fn.__name__] = fn
            return fn
        return register


def _registered():
    tools = Tools()
    fasteners.register_fastener_tools(tools)
    return tools.functions


def _fixture_faces():
    shank = {'concavity': 'boss', 'radius': 3., 'axis': [0, 0, 1],
             'axis_point': [0, 0, 6.5], 'sid': 'shaft'}
    flats = [{'normal': [1, 0, 0], 'centroid': [5, 0, 2]},
             {'normal': [-1, 0, 0], 'centroid': [-5, 0, 2]}]
    bolt = {'component': 'bolt', 'bbox': {'min': [-6, -6, 0], 'max': [6, 6, 9]}}
    bore = {'concavity': 'bore', 'radius': 3.5, 'axis': [0, 0, 1],
            'axis_point': [0, 0, 15], 'sid': 'hole'}
    plate = {'component': 'plate', 'bbox': {'min': [-15, -15, 10], 'max': [15, 15, 20]}}
    return {'bolt': [(bolt, [shank], flats)], 'plate': [(plate, [bore], [])]}


_META = {'family': 'hex_bolt', 'size': 'M6', 'specs': {'hex_af': 10., 'length': 5.}}


def test_short_screw_and_unknown_thread_evidence():
    row = fasteners._fastener_row('bolt', _META, _fixture_faces(), None, None)
    assert row['status'] == 'fail'
    reach = next(c for c in row['checks'] if c['check'] == 'axial_reach')
    assert reach['status'] == 'fail' and reach['bore_axial_point_mm'] == 15
    assert next(c for c in row['checks'] if c['check'] == 'thread_engagement')['status'] == 'not_evaluated'
    assert next(c for c in row['checks'] if c['check'] == 'through_or_blind')['status'] == 'not_evaluated'


def test_stale_nominal_is_not_geometry(monkeypatch):
    faces = _fixture_faces()
    faces['bolt'][0][1][0]['radius'] = 4
    row = fasteners._fastener_row('bolt', _META, faces, None, None)
    assert row['status'] == 'not_evaluated'
    assert 'stale' in row['checks'][0]['reason']


def _access(cid, meta, faces):
    row = fasteners._access_row(cid, meta, faces)
    fasteners._check_tools('doc', [row])
    return row


def test_socket_uses_both_standard_diameters_and_incomplete_is_not_pass(monkeypatch):
    captured = []
    def call(method, params):
        assert method == 'eval_envelope_clearance'
        captured.append(params)
        return {'complete': False, 'results': [{'hits': [], 'failed': []},
                                               {'hits': [], 'failed': [{'reason': 'failed'}]}]}
    monkeypatch.setattr(fasteners.cb, 'call', call)
    row = _access('bolt', _META, _fixture_faces())
    assert row['status'] == 'not_evaluated'
    sections = captured[0]['solids']
    assert sections[0]['cylinder']['radius'] == 15.5 / 2
    assert sections[1]['cylinder']['radius'] == 24 / 2
    assert 'ISO 2725-1:2017 Table 3' in row['source']


@pytest.mark.parametrize('joint,hole,fastener,expected', [
    # Worked floating example: 3.5 mm screws in 3.94 mm holes, 0.44 mm for each part.
    ('floating', 3.94, 3.5, .44),
    # Worked fixed example: M12 screw, 13.4 mm smallest hole, 0.70 mm for each part.
    ('fixed', 13.4, 12.0, .70)])
def test_position_allowance_matches_worked_examples(joint, hole, fastener, expected):
    def check(zone):
        pos = {'bolt': {'joint': joint, 'hole_position_mm': zone,
                        'hole_mmc_mm': hole, 'fastener_mmc_mm': fastener}}
        row = fasteners._fastener_row('bolt', _META, _fixture_faces(), pos, None)
        return next(c for c in row['checks'] if c['check'] == 'position_tolerance')

    assert check(expected - .01)['status'] == 'pass'
    over = check(expected + .01)
    assert over['status'] == 'fail'
    assert over['maximum_diametral_zone_mm'] == pytest.approx(expected)
    assert joint in over['reason'] and f'{expected:g} mm' in over['reason']
    assert ('projected tolerance zone' in over.get('assumption', '')) == (joint == 'fixed')


@pytest.mark.parametrize('joint', ['fixed', 'floating'])
def test_position_zone_that_passes_always_assembles(joint):
    """Worst case without the formula: every hole at the edge of its zone, no overlap with the screw."""
    hole, fastener = 7.0, 6.0
    pos = {'bolt': {'joint': joint, 'hole_position_mm': .4, 'hole_mmc_mm': hole, 'fastener_mmc_mm': fastener}}
    row = fasteners._fastener_row('bolt', _META, _fixture_faces(), pos, None)
    zone = next(c for c in row['checks'] if c['check'] == 'position_tolerance')['maximum_diametral_zone_mm']
    shift = zone / 2  # a diametral zone lets each axis move by half of it
    if joint == 'floating':  # the opening shared by two clearance holes shifted apart
        room = hole - 2 * shift - fastener
    else:                    # the screw stands on the shifted tapped hole
        room = 2 * (hole / 2 - fastener / 2 - 2 * shift)
    assert room == pytest.approx(0, abs=1e-9)


@pytest.mark.parametrize('joint', ['fixed', 'floating'])
def test_position_allowance_requires_mmc(joint):
    pos = {'bolt': {'joint': joint, 'hole_position_mm': .4,
                    'hole_mmc_mm': 7, 'fastener_mmc_mm': 6}}
    row = fasteners._fastener_row('bolt', _META, _fixture_faces(), pos, None)
    check = next(c for c in row['checks'] if c['check'] == 'position_tolerance')
    assert check['status'] == 'pass'
    del pos['bolt']['hole_mmc_mm']
    with pytest.raises(ValueError):
        fasteners._fastener_row('bolt', _META, _fixture_faces(), pos, None)


def test_model_hit_does_not_prove_actual_socket_blocked(monkeypatch):
    monkeypatch.setattr(fasteners.cb, 'call', lambda method, params: {
        'complete': True, 'results': [
            {'hits': [{'component': 'obstacle'}], 'failed': []},
            {'hits': [], 'failed': []}]})
    row = _access('bolt', _META, _fixture_faces())
    assert row['status'] == 'not_evaluated'
    assert row['modeled_envelope_status'] == 'fail'

def test_hex_key_uses_geometry_checked_recess(monkeypatch):
    faces = _fixture_faces()
    faces['bolt'][0][1][0]['axis_point'] = [0, 0, 2.5]
    faces['bolt'][0][2][:] = [
        {'normal': [1, 0, 0], 'centroid': [-2.5, 0, 8]},
        {'normal': [-1, 0, 0], 'centroid': [2.5, 0, 8]}]
    meta = {'family': 'shcs', 'size': 'M6', 'specs': {'socket_key_width': 5}}
    calls = []
    def call(method, params):
        calls.append(params)
        return {'complete': True, 'results': [{'hits': [], 'failed': []}]}
    monkeypatch.setattr(fasteners.cb, 'call', call)
    row = _access('bolt', meta, faces)
    assert row['tool'] == 'hex key' and row['status'] == 'not_evaluated'
    assert calls[0]['solids'][0]['cylinder']['radius'] == pytest.approx(5 / 3**.5)


def test_exact_finite_cylinders_detect_blind_bottom_and_stack():
    faces = _fixture_faces()
    shank = faces['bolt'][0][1][0]
    shank['cylinder'] = {'complete_cylinder': True, 'axial_start': [0, 0, 4],
                         'axial_end': [0, 0, 9]}
    faces['bolt'][0][2].append({'normal': [0, 0, -1], 'centroid': [0, 0, 0]})
    plate, rounds, _ = faces['plate'][0]
    plate['bbox'] = {'min': [-15, -15, 5], 'max': [15, 15, 8]}
    rounds[0]['axis_point'] = [0, 0, 6.5]
    rounds[0]['cylinder'] = {'complete_cylinder': True, 'axial_start': [0, 0, 5],
                             'axial_end': [0, 0, 8], 'ends': [
                                 {'classification': 'unknown'},
                                 {'classification': 'closed_bottom'}]}
    row = fasteners._fastener_row('bolt', _META, faces, None, None)
    blind = next(c for c in row['checks'] if c['check'] == 'through_or_blind')
    bottom = next(c for c in row['checks'] if c['check'] == 'blind_bottom_clearance')
    grip = next(c for c in row['checks'] if c['check'] == 'grip')
    assert blind['classification'] == 'blind'
    assert bottom['status'] == 'fail' and bottom['modeled_tip_to_bottom_mm'] == -1
    assert grip['candidate_span_mm'] == 3 and grip['status'] == 'not_evaluated'


def test_through_geometry_and_iso_series_do_not_invent_clearance_role():
    faces = _fixture_faces()
    bore = faces['plate'][0][1][0]
    bore['cylinder'] = {'complete_cylinder': True, 'axial_start': [0, 0, 10],
                        'axial_end': [0, 0, 20], 'ends': [
                            {'classification': 'open_to_exterior'},
                            {'classification': 'open_to_exterior'}]}
    row = fasteners._fastener_row('bolt', _META, faces, None, None)
    through = next(c for c in row['checks'] if c['check'] == 'through_or_blind')
    iso = next(c for c in row['checks'] if c['check'] == 'iso273_clearance')
    assert through['classification'] == 'through' and through['status'] == 'pass'
    assert iso['modeled_meets_iso273'] is True and iso['status'] == 'not_evaluated'


def test_rotated_shank_uses_world_endpoints():
    faces = _fixture_faces()
    direction = [2**-.5, 0, 2**-.5]
    shank = faces['bolt'][0][1][0]
    shank['axis'] = direction
    shank['axis_point'] = [6.5 * x for x in direction]
    shank['cylinder'] = {'complete_cylinder': True,
                         'axial_start': [4 * x for x in direction],
                         'axial_end': [9 * x for x in direction]}
    faces['bolt'][0][2].append({'normal': [-x for x in direction], 'centroid': [0, 0, 0]})
    _, shaft, error = fasteners._shaft('bolt', _META, faces)
    assert error is None
    assert shaft['shank_segment'] == pytest.approx([4, 9])
    assert shaft['head_axis'] == pytest.approx([-x for x in direction])


def test_counterbore_requires_transition_at_shared_end():
    shaft = {'axis': [0, 0, 1]}
    def bore(sid, diameter, segment, ends):
        return {'component': 'plate', 'sid': sid, 'diameter_mm': diameter,
                'axis_point': [0, 0, 0], 'axial_segment_mm': segment,
                'ends': [{'classification': c} for c in ends]}
    minor = bore('minor', 7, [0, 5], ['unknown', 'coaxial_transition'])
    major = bore('major', 12, [5, 8], ['coaxial_transition', 'unknown'])
    result = fasteners._counterbore_geometry(shaft, [minor, major])
    assert result['candidates'][0]['major_depth_mm'] == 3
    major['axial_segment_mm'] = [6, 8]
    assert not fasteners._counterbore_geometry(shaft, [minor, major])['candidates']


def test_complete_annular_seat_requires_finite_support():
    faces = _fixture_faces()
    shank = faces['bolt'][0][1][0]
    shank['cylinder'] = {'complete_cylinder': True, 'axial_start': [0, 0, 4],
                         'axial_end': [0, 0, 9]}
    head = {'center': [0, 0, 4], 'normal': [0, 0, 1], 'inner_radius': 3,
            'outer_radius': 5, 'adjacency_complete': True}
    faces['bolt'][0][2].extend([{'normal': [0, 0, -1], 'centroid': [0, 0, 0]},
                                {'sid': 'head', 'normal': [0, 0, 1], 'centroid': [0, 0, 4],
                                 'bearing_annulus': head}])
    support = dict(head, normal=[0, 0, -1], inner_radius=2.5, outer_radius=6)
    faces['plate'][0][2].append({'sid': 'seat', 'bearing_annulus': support})
    nominal, shaft, error = fasteners._shaft('bolt', _META, faces)
    assert error is None and nominal == 6
    assert fasteners._bearing_seat('bolt', shaft, faces)['status'] == 'pass'
    support['outer_radius'] = 4
    assert fasteners._bearing_seat('bolt', shaft, faces)['status'] == 'not_evaluated'


def test_missing_evidence_never_passes(monkeypatch):
    tools = _registered()
    monkeypatch.setattr(fasteners, '_doc', lambda doc: doc)
    monkeypatch.setattr(fasteners, '_world', lambda doc, components: ([], [], [], {}))
    monkeypatch.setattr(fasteners, '_faces', lambda doc, bodies, only=None: ({}, []))
    for name in ('fastener_check', 'tool_access_check'):
        result = json.loads(tools[name](doc_id='doc'))
        assert result['status'] == 'not_evaluated'


def test_discovers_nuts_and_washers_without_guessing_their_role(monkeypatch):
    components = [{'id': 'nut'}, {'id': 'washer'}, {'id': 'plate'}]
    monkeypatch.setattr(fasteners.cb, 'call', lambda method, params: (
        {'tree': {'components': components}} if method == 'doc_tree' else {'bodies': []}))
    metadata = {'nut': {'family': 'hex_nut', 'size': 'M6'},
                'washer': {'family': 'washer_flat', 'size': 'M6'}, 'plate': {}}
    monkeypatch.setattr(fasteners, '_source', lambda doc, comp: metadata[comp['id']])
    _, candidates, unknown, _ = fasteners._world('assembly', None)
    assert [cid for cid, _ in candidates] == ['nut', 'washer'] and not unknown
    for cid, meta in candidates:
        assert fasteners._fastener_row(cid, meta, {}, None, None)['status'] == 'not_evaluated'


def test_thread_calculator_receives_real_material_and_never_assumes_thread(monkeypatch):
    req = {'bolt': {'receiving_component': 'plate', 'material_id': 'alu_6061',
                    'grade': '8.8', 'pitch_mm': 1.0}}
    row = fasteners._fastener_row('bolt', _META, _fixture_faces(), None, req)
    engagement = next(c for c in row['checks'] if c['check'] == 'thread_engagement')
    assert engagement['calculation']['ok']
    assert engagement['calculation']['inputs']['internal_material_id'] == 'alu_6061'
    assert engagement['status'] == 'fail' and engagement['maximum_possible_overlap_mm'] == 0


@pytest.mark.skipif(not cb.available(), reason='CAD engine unavailable')
def test_short_bolt_and_blocked_socket_in_real_assembly(tmp_path, monkeypatch):
    from services.mcp.test_cad_tools import _call
    monkeypatch.setenv('CHUDWARE_PROJECT_DIR', str(tmp_path))
    docs = []
    try:
        bolt = cb.call('parts_make', {'family': 'hex_bolt', 'size': 'M6', 'length_mm': 5})['doc_id']
        docs.append(bolt)
        bolt_path = str(tmp_path / 'bolt.step+')
        cb.call('doc_save', {'doc_id': bolt, 'path': bolt_path})
        nut = cb.call('parts_make', {'family': 'hex_nut', 'size': 'M6'})['doc_id']
        docs.append(nut)
        nut_path = str(tmp_path / 'nut.step+')
        cb.call('doc_save', {'doc_id': nut, 'path': nut_path})
        plate = cb.call('doc_new', {'name': 'fastener_plate_' + uuid.uuid4().hex,
                                    'kind': 'part', 'resume_if_open': False})['doc_id']
        docs.append(plate)
        result = cb.call('doc_apply_ops', {'doc_id': plate, 'ops': [
            cb.feat('box', 'Plate', {'length': cb.dim(30), 'width': cb.dim(30), 'height': cb.dim(10)}),
            {'op': 'add_feature', 'feature': {'type': 'hole', 'name': 'Bore',
             'params': {'face': {'of': 'face', 'side': 'top'}, 'style': 'simple',
                        'diameter': 7, 'end': 'through_all', 'positions': [[0, 0]]}}},
        ]})
        assert all(s['ok'] for s in result['rebuild']['feature_status']), result
        plate_path = str(tmp_path / 'plate.step+')
        cb.call('doc_save', {'doc_id': plate, 'path': plate_path})
        blocker = cb.call('doc_new', {'name': 'socket_blocker_' + uuid.uuid4().hex,
                                      'kind': 'part', 'resume_if_open': False})['doc_id']
        docs.append(blocker)
        result = cb.call('doc_apply_ops', {'doc_id': blocker, 'ops': [
            cb.feat('box', 'Blocker', {'length': cb.dim(2), 'width': cb.dim(2), 'height': cb.dim(4)})]})
        assert all(s['ok'] for s in result['rebuild']['feature_status']), result
        blocker_path = str(tmp_path / 'blocker.step+')
        cb.call('doc_save', {'doc_id': blocker, 'path': blocker_path})
        assembly = cb.call('doc_new', {'name': 'fastener_assembly_' + uuid.uuid4().hex,
                                       'kind': 'assembly', 'resume_if_open': False})['doc_id']
        docs.append(assembly)
        for path, at in ((bolt_path, [0, 0, 0]), (plate_path, [0, 0, 15]),
                         (blocker_path, [7, 0, -10])):
            placed, _ = _call('asm_add_component', {'doc_id': assembly, 'path': path, 'at': at})
            assert placed['ok'], placed
        result, _ = _call('fastener_check', {'doc_id': assembly})
        assert result['ok'] and result['status'] == 'fail', result
        bolt_row = next(r for r in result['fasteners'] if r.get('family') == 'hex_bolt')
        assert any(c['check'] == 'axial_reach' and c['status'] == 'fail' for c in bolt_row['checks']), bolt_row
        access, _ = _call('tool_access_check', {'doc_id': assembly})
        assert access['ok'] and access['status'] == 'not_evaluated', access
        bolt_access = next(r for r in access['fasteners'] if r.get('family') == 'hex_bolt')
        assert bolt_access['modeled_envelope_status'] == 'fail', bolt_access
        assert any(r['hits'] for r in bolt_access['results']), bolt_access
        rotated = cb.call('doc_new', {'name': 'rotated_fastener_' + uuid.uuid4().hex,
                                      'kind': 'assembly', 'resume_if_open': False})['doc_id']
        docs.append(rotated)
        placed, _ = _call('asm_add_component', {'doc_id': rotated, 'path': bolt_path,
                                                  'rotate': [0, 1, 0], 'angle': 45})
        assert placed['ok'], placed
        rotated_result, _ = _call('fastener_check', {'doc_id': rotated})
        rotated_bolt = next(r for r in rotated_result['fasteners'] if r.get('family') == 'hex_bolt')
        assert rotated_bolt['geometry']['shank_axial_segment_mm'] is not None, rotated_bolt
        assert abs(rotated_bolt['geometry']['axis'][0]) == pytest.approx(2**-.5, abs=1e-5)
        nut_assembly = cb.call('doc_new', {'name': 'short_nut_' + uuid.uuid4().hex,
                                           'kind': 'assembly', 'resume_if_open': False})['doc_id']
        docs.append(nut_assembly)
        for path, at in ((bolt_path, [0, 0, 0]), (nut_path, [0, 0, 15])):
            placed, _ = _call('asm_add_component', {'doc_id': nut_assembly, 'path': path, 'at': at})
            assert placed['ok'], placed
        short, _ = _call('fastener_check', {'doc_id': nut_assembly})
        assert short['ok'] and short['status'] == 'fail', short
        short_bolt = next(r for r in short['fasteners'] if r.get('family') == 'hex_bolt')
        nut_row = next(r for r in short['fasteners'] if r.get('family') == 'hex_nut')
        assert any(c['check'] == 'axial_reach' and c['status'] == 'fail'
                   and c.get('component') == nut_row['component'] for c in short_bolt['checks']), short_bolt
    finally:
        for doc in reversed(docs):
            cb.call('doc_close', {'doc_id': doc})


def test_faces_are_read_in_batches_and_a_failed_body_is_named(monkeypatch):
    asked = []

    def call(method, params):
        ids = params['query']['body_ids']
        asked.append(ids)
        return {'bodies': [{'body_id': i, 'error': 'broken'} if i == 2 else {'body_id': i, 'matches': [
            {'surf': 'plane', 'topo': i}, {'surf': 'cylinder', 'topo': i}, {'surf': 'cone'}]} for i in ids]}
    monkeypatch.setattr(fasteners.cb, 'call', call)
    bodies = [{'component': f'k{i}'} for i in range(1, 71)]
    faces, errors = fasteners._faces('doc', bodies)
    assert [len(ids) for ids in asked] == [32, 32, 6] and sum(asked, []) == list(range(1, 71))
    assert errors == [{'component': 'k2', 'reason': 'broken'}] and len(faces) == 69
    assert faces['k70'] == [(bodies[69], [{'surf': 'cylinder', 'topo': 70}], [{'surf': 'plane', 'topo': 70}])]
    asked.clear()
    assert list(fasteners._faces('doc', bodies, only={'k5', 'k60'})[0]) == ['k5', 'k60'] and asked == [[5, 60]]
    monkeypatch.setattr(fasteners.cb, 'call', lambda *a: {'ok': False})
    faces, errors = fasteners._faces('doc', bodies[:3])
    assert not faces and [e['component'] for e in errors] == ['k1', 'k2', 'k3']


def test_tools_of_all_screws_share_queries_and_keep_their_own_results(monkeypatch):
    asked = []

    def call(method, params):
        asked.append(params['solids'])
        return {'ok': False, 'complete': False, 'source_failures': [], 'results': [
            {'id': s['id'], 'hits': [{'component': 'wall'}] if s['ignore'] == ['k3'] else [],
             'failed': [{'component': 'x'}] if s['ignore'] == ['k4'] else []} for s in params['solids']]}
    monkeypatch.setattr(fasteners.cb, 'call', call)
    rows = [{'component': f'k{i}', 'sections': [{'id': 'operating_end'}, {'id': 'drive_end'}]} for i in range(40)]
    rows.insert(1, {'component': 'nut', 'status': 'not_evaluated'})
    fasteners._check_tools('doc', rows)
    assert [len(solids) for solids in asked] == [64, 16]
    states = {r['component']: r.get('modeled_envelope_status') for r in rows}
    assert states.pop('nut') is None and states.pop('k3') == 'fail' and states.pop('k4') == 'not_evaluated'
    assert set(states.values()) == {'pass'} and all(len(r['results']) == 2 for r in rows if 'sections' in r)
    monkeypatch.setattr(fasteners.cb, 'call', lambda *a: {'source_failures': [{'reason': 'gone'}], 'results': [
        {'hits': []}, {'hits': []}]})
    fasteners._check_tools('doc', rows[:1])
    assert rows[0]['modeled_envelope_status'] == 'not_evaluated' and rows[0]['source_failures']


@pytest.mark.skipif(not cb.available(), reason='CAD engine unavailable')
def test_several_bodies_in_one_query_answer_like_one_each():
    doc = cb.call('doc_new', {'name': 'bodies_' + uuid.uuid4().hex, 'kind': 'part', 'resume_if_open': False})['doc_id']
    try:
        cb.call('doc_apply_ops', {'doc_id': doc, 'ops': [
            cb.feat('box', 'A', {'length': cb.dim(9), 'width': cb.dim(8), 'height': cb.dim(7)}),
            cb.feat('cylinder', 'B', {'radius': cb.dim(3), 'height': cb.dim(5), 'at': [40, 0, 0], 'mode': 'new'})]})

        def ask(**query):
            return cb.call('doc_query', {'doc_id': doc, 'query': {'of': 'face', 'fastener_geometry': True, **query}})
        second, first, missing = ask(body_ids=[2, 1, 9])['bodies']
        assert second.pop('body_id') == 2 and first.pop('body_id') == 1 and missing['body_id'] == 9
        assert second == ask(body_id=2) and first == ask(body_id=1) and 'out of range' in missing['error']
        for bad in ([0], ['1'], 1):
            with pytest.raises(Exception, match='body_ids'):
                ask(body_ids=bad)
    finally:
        cb.call('doc_close', {'doc_id': doc})


def test_quick_bore_filter_keeps_every_bore_the_exact_test_accepts():
    rng = random.Random(5)

    def turned(axis, degrees):
        side = fasteners._unit([rng.gauss(0, 1) for _ in range(3)])
        return [a + math.tan(math.radians(degrees)) * s for a, s in zip(axis, side)]
    accepted = 0
    for _ in range(120):
        axis = fasteners._unit([rng.gauss(0, 1) for _ in range(3)])
        point = [rng.uniform(-900, 900) for _ in range(3)]
        rounds = []
        for i in range(60):
            radius = rng.choice([.4, 1, 3, 25])
            along, off = rng.uniform(-2000, 2000), rng.choice([0, .5, .999999, 1, 1.000001, 3, 25, 60])
            side = fasteners._unit(_cross(axis, [rng.gauss(0, 1) for _ in range(3)]))
            bent = turned(axis, rng.choice([0, 1e-9, 5e-8, 1e-6, .01, .3, .499, .501, 2, 90]))
            rounds.append({'sid': i, 'radius': radius, 'concavity': rng.choice(['bore', 'concave', 'boss']),
                           'axis': [rng.choice([-1, 1, 7]) * a for a in bent],
                           'axis_point': [p + along * a + off * s for p, a, s in zip(point, axis, side)]})
        rounds += [{'radius': 1, 'concavity': 'bore', 'axis': bad, 'axis_point': point}
                   for bad in ([0, 0, 0], None, [1, 2])]
        want = [r['sid'] for r in rounds[:60] if r['concavity'] != 'boss'
                and fasteners._axis_angle_deg(axis, r['axis']) <= .5
                and fasteners._perp_distance_between_axes(point, axis, r['axis_point'], r['axis']) <= max(1., r['radius'])]
        shaft = {'face': {'axis_point': point}, 'axis': axis}
        table = fasteners._bore_axes({'bolt': [({}, rounds, [])], 'plate': [({}, rounds, [])]})
        found, truncated = fasteners._bores('bolt', shaft, table)
        assert [b['sid'] for b in found] == want and {b['component'] for b in found} <= {'plate'} and not truncated
        accepted += len(want)
    assert accepted > 200
    assert fasteners._bores('bolt', shaft, fasteners._bore_axes({})) == ([], False)


@pytest.mark.skipif(not cb.available(), reason='CAD engine unavailable')
def test_bore_from_the_outermost_plane_of_a_body_with_crossing_bores_is_open():
    # The kernel's box of this body is 1e-7 mm too large, and the opening was called unknown.
    doc = cb.call('doc_new', {'name': 'open_' + uuid.uuid4().hex, 'kind': 'part', 'resume_if_open': False})['doc_id']

    def hole(name, side, at, **params):
        return {'op': 'add_feature', 'feature': {'type': 'hole', 'name': name, 'params': {
            'face': {'of': 'face', 'side': side}, 'style': 'simple', 'positions': [at], **params}}}
    try:
        cb.call('doc_apply_ops', {'doc_id': doc, 'ops': [
            cb.feat('box', 'B', {'length': cb.dim(60), 'width': cb.dim(40), 'height': cb.dim(12.5)}),
            hole('H1', 'top', [-1.34, -14.82], diameter=6.6, end='blind', depth=6.25),
            hole('H4', 'front', [4.61, 0], diameter=4.2, end='through_all', style='cbore', cbore_d=9, cbore_depth=2),
            hole('H6', 'top', [.95, 11.63], diameter=6.6, end='blind', depth=6.25)]})
        rows = cb.call('doc_query', {'doc_id': doc, 'query': {
            'of': 'face', 'surf': 'cylinder', 'fastener_geometry': True}})['matches']
        bore = next(r['cylinder'] for r in rows if r['cylinder']['radius'] == pytest.approx(3.3)
                    and r['cylinder']['axis_point'][1] == pytest.approx(-14.82))
        assert sorted(e['classification'] for e in bore['ends']) == ['closed_bottom', 'open_to_exterior']
    finally:
        cb.call('doc_close', {'doc_id': doc})
