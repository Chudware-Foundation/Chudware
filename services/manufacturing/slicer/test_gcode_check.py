"""Hermetic consumer-visible preflight checks for annotated and ordinary G-code."""
from __future__ import annotations

import math
import time
from pathlib import Path

import numpy as np
import pytest
from scipy import ndimage

from .gcode_check import parse_gcode, verify_gcode
from . import gcode_check


_START = 'G90\nM83\nG28\nM190 S60\nM109 S220\n'
_END = 'M104 S0\nM140 S0\n'


def _layer(z, role='Perimeter', x=10.0, length=20, height=.2):
    return (f';LAYER_CHANGE\n;Z:{z}\n;HEIGHT:{height}\n;TYPE:{role}\n;WIDTH:0.45\n'
            f'G1 Z{z}\nG1 X{x} Y10\nG1 X{x+length} Y10 E1\nG1 Y10.4 E.1\nG1 X{x} Y10.4 E1\n')


def _verify(tmp_path, text, **kwargs):
    path = tmp_path/'print.gcode'
    path.write_text(text)
    result = verify_gcode(path, nozzle_mm=.4, material='PLA', bed_polygon=[(0,0),(100,0),(100,100),(0,100)], max_height_mm=100, **kwargs)
    return {row['check']:row for row in result['checks']}, result


@pytest.mark.parametrize('width', ['nan', 'inf', '-inf', '0', '-1', '1e30', '1e1000', 'garbage'])
def test_hostile_width_refuses_before_geometry(tmp_path, monkeypatch, width):
    text = _START + _layer(.2).replace(';WIDTH:0.45', f';WIDTH:{width}') + _END
    path = tmp_path/'hostile.gcode'
    path.write_text(text)
    monkeypatch.setattr(gcode_check, '_geometry', lambda model: pytest.fail('hostile WIDTH reached geometry'))
    with pytest.raises(ValueError, match='WIDTH'):
        parse_gcode(path)
    result = verify_gcode(path)
    assert result['ok'] is False
    assert result['status'] == 'fail'
    assert result['checks'][0]['check'] == 'analysis_budget'


@pytest.mark.parametrize("command", ["M997", "M500", "M502", "M28 firmware.bin",
                                    "M993", "M994", "N12m0997*23", "SAVE_CONFIG"])
def test_firmware_maintenance_is_not_print_ready(tmp_path, command):
    checks, result = _verify(tmp_path, _START + _layer(.2) + command + "\n" + _END)
    assert result["ok"] is False
    assert checks["unsafe_print_file"]["status"] == "fail"
    assert "not a print operation" in checks["unsafe_print_file"]["note"]


@pytest.mark.parametrize("suffix,body", [
    (".bin", b"G28\n"),
    (".bgcode", b"GCDE\x00\x01\xfe\xff"),
    (".gcode", b"\x00\x01\x02\xff"),
])
def test_binary_or_firmware_files_cannot_pass_gcode_verification(tmp_path, suffix, body):
    path = tmp_path / ("firmware" + suffix)
    path.write_bytes(body)
    result = verify_gcode(path)
    assert result["ok"] is False
    assert result["checks"][0]["check"] == "unsafe_print_file"


@pytest.mark.parametrize('floating', [False, True])
def test_morphology_budget_refuses_before_kernel_allocation(tmp_path, monkeypatch, floating):
    monkeypatch.setattr(gcode_check, '_MAX_KERNEL_SAMPLES', 1)
    original_ogrid = gcode_check.np.ogrid

    class BoundedGrid:
        def __getitem__(self, key):
            assert all(part.stop - part.start == 1 for part in key)
            return original_ogrid[key]

    monkeypatch.setattr(gcode_check.np, 'ogrid', BoundedGrid())
    text = _START + (_layer(.2).replace('WIDTH:0.45', 'WIDTH:0.01') + _layer(.4, x=60)
                     if floating else _layer(.2)) + _END
    checks, result = _verify(tmp_path, text)
    assert result['ok'] is False
    assert 'Morphology kernel' in checks['analysis_budget']['note']


def test_path_sampling_budget_refuses_before_repeating_samples(tmp_path, monkeypatch):
    monkeypatch.setattr(gcode_check, '_MAX_PATH_SAMPLES', 10)
    monkeypatch.setattr(gcode_check.np, 'repeat', lambda *args, **kwargs: pytest.fail('oversized samples allocated'))
    checks, result = _verify(tmp_path, _START + _layer(.2) + _END)
    assert result['ok'] is False
    assert 'sampling budget' in checks['analysis_budget']['note']


def test_oversized_grid_is_refused_not_safe_warning(tmp_path):
    checks, result = _verify(tmp_path, _START + _layer(.2, length=100_000) + _END)
    assert result['ok'] is False
    assert 'grid budget' in checks['analysis_budget']['note']


def test_plate_coverage_uses_deposition_not_labels_travel_or_support(tmp_path):
    objects = [{'object': 'left', 'bbox_mm': [8, 8, 32, 12]},
               {'object': 'right', 'bbox_mm': [48, 8, 72, 12]}]
    text = (_START + _layer(.2) + 'M486 S1\nM486 Aright.stl\nG1 X50 Y10\n'
            + _layer(.2, role='Skirt/Brim', x=50) + _layer(.2, role='Support material', x=50))
    checks, result = _verify(tmp_path, text + _END, planned_objects=objects)
    assert not result['ok'] and checks['plate_coverage']['metrics']['missing'] == ['right']
    checks, _ = _verify(tmp_path, text + _layer(.2, x=50) + _END, planned_objects=objects)
    assert checks['plate_coverage']['status'] == 'pass'
    # A single centered block can put material in both slots and bridge the gap.
    checks, _ = _verify(tmp_path, _START + _layer(.2, length=60) + _END, planned_objects=objects)
    assert checks['plate_coverage']['status'] == 'fail'
    assert checks['plate_coverage']['metrics']['crossing_segments'] == 2


def test_supported_layers_pass_and_metadata(tmp_path):
    text = '; generated by PrusaSlicer 2.9.6\n'+_START+_layer(.2)+_layer(.4)+_END+'; filament used [g] = 1.24\n; estimated printing time (normal mode) = 1h 2m 3s\n'
    checks, result = _verify(tmp_path,text,expect_nozzle_c=220,expect_bed_c=60)
    assert checks['floating_extrusion']['status']=='pass'
    assert checks['heat_before_extrude']['status']=='pass'
    assert result['stats']['filament_g']==1.24
    assert result['stats']['print_time_s']==3723
    assert result['stats']['slicer']=='PrusaSlicer 2.9.6'


@pytest.mark.parametrize('role, expected', [('Perimeter','fail'),('Bridge infill','fail'),('Overhang perimeter','fail'),('Skirt/Brim','pass')])
def test_long_midair_hard_and_anchored_paths_fail(tmp_path,role,expected):
    checks, _ = _verify(tmp_path,_START+_layer(.2)+_layer(.4,role=role,x=60)+_END)
    floating = checks['floating_extrusion']
    assert floating['status']==expected
    if expected=='fail':
        category = 'hard' if role == 'Perimeter' else 'anchored'
        assert floating['metrics']['classes'][category]['max_run_mm']>10
        assert floating['regions'][0]['z_mm']==.4
        assert floating['regions'][0]['centroid'][0]>60
        assert floating['regions'][0]['type']==role


def _ring(z, arcs, radius=10.0):
    """One round wall about (50, 50): two half circles, or the same wall in short lines."""
    head = (f';LAYER_CHANGE\n;Z:{z}\n;HEIGHT:.2\n;TYPE:External perimeter\n;WIDTH:0.45\n'
            f'G1 Z{z}\nG1 X{50 + radius} Y50\n')
    if arcs == 'centre':
        return head + f'G3 X{50 - radius} Y50 I{-radius} J0 E1\nG3 X{50 + radius} Y50 I{radius} J0 E1\n'
    if arcs == 'radius':
        return head + (f'G2 X50 Y{50 - radius} R{radius} E.5\nG2 X{50 - radius} Y50 R{radius} E.5\n'
                       f'G2 X{50 + radius} Y50 I{radius} J0 E1\n')
    points = [(50 + radius * math.cos(math.radians(a)), 50 + radius * math.sin(math.radians(a)))
              for a in range(5, 361, 5)]
    return head + ''.join(f'G1 X{x:.3f} Y{y:.3f} E.02778\n' for x, y in points)


@pytest.mark.parametrize('arcs', ['centre', 'radius'])
def test_arc_moves_are_followed(tmp_path, arcs):
    """PrusaSlicer writes round walls as G2/G3 for many printers."""
    checks, result = _verify(tmp_path, _START + _ring(.2, 'lines') + _ring(.4, arcs) + _ring(.6, 'lines') + _END)
    floating = checks['floating_extrusion']
    assert floating['status'] == 'pass', floating
    assert floating['metrics']['unsupported_motion_commands'] == 0
    assert result['stats']['by_type_mm']['External perimeter'] == pytest.approx(3 * 2 * math.pi * 10, rel=2e-3)
    # A wider ring has nothing under it.
    checks, _ = _verify(tmp_path, _START + _ring(.2, 'lines') + _ring(.4, arcs, radius=14.0) + _END)
    assert checks['floating_extrusion']['status'] == 'fail'
    assert checks['floating_extrusion']['metrics']['unsupported_motion_commands'] == 0


def test_an_arc_bulging_off_the_bed_is_out_of_bounds(tmp_path):
    text = _START + _layer(.2) + 'G1 X90 Y40\nG3 X90 Y60 I0 J10 E1\n' + _END
    assert _verify(tmp_path, text)[0]['bounds']['status'] == 'pass'
    text = _START + _layer(.2) + 'G1 X95 Y40\nG3 X95 Y60 I0 J10 E1\n' + _END
    assert _verify(tmp_path, text)[0]['bounds']['status'] == 'fail'


@pytest.mark.parametrize('tail', [False, True])
def test_bounds_processes_short_layers_oversized_layer_and_tail_in_batches(tmp_path, monkeypatch, tail):
    # Five one-segment layers, one larger layer, and an optional two-segment tail.
    short_layers = ''.join(f'G1 Z{.2 * i:.1f}\nG1 X-1 Y0\nG1 X0 E1\n' for i in range(1, 6))
    oversized_layer = 'G1 Z1.2\nG1 X0 Y0\n' + 'G1 X11 E1\nG1 X0 E1\n' * 6 + 'G1 X10 E1\n'
    tail_text = 'G1 Z1.4\nG1 X10 Y10\nG1 X-1 E1\nG1 X10 E1\n' if tail else ''
    text = _START + short_layers + oversized_layer + tail_text + _END

    calls = []
    original_inside = gcode_check._inside

    def recording_inside(points, polygon):
        calls.append(len(points))
        return original_inside(points, polygon)

    monkeypatch.setattr(gcode_check, '_BOUNDS_BATCH_SEGMENTS', 5)
    monkeypatch.setattr(gcode_check, '_inside', recording_inside)
    path = tmp_path / 'batched.gcode'
    path.write_text(text)
    result = verify_gcode(path, bed_polygon=[(0, 0), (10, 0), (10, 10), (0, 10)])
    bounds = next(row for row in result['checks'] if row['check'] == 'bounds')
    assert calls == ([10, 10, 10, 10] if tail else [10, 10, 10, 6])
    assert bounds['metrics']['outside_endpoints'] == 17 + 2 * bool(tail)


def test_bounds_empty_print_and_missing_bed(tmp_path, monkeypatch):
    empty_path = tmp_path / 'empty.gcode'
    empty_path.write_text(_START + _END)
    empty = verify_gcode(empty_path, bed_polygon=[(0, 0), (10, 0), (10, 10), (0, 10)])
    assert empty['checks'][0]['check'] == 'bounds'
    assert empty['checks'][0]['status'] == 'pass'
    assert empty['checks'][0]['metrics']['outside_endpoints'] == 0

    no_bed_path = tmp_path / 'no-bed.gcode'
    no_bed_path.write_text(_START + _layer(.2) + _END)
    monkeypatch.setattr(gcode_check, '_outside_endpoints', lambda *args: pytest.fail('bounds helper called without a bed'))
    no_bed = verify_gcode(no_bed_path)
    bounds = next(row for row in no_bed['checks'] if row['check'] == 'bounds')
    assert bounds['status'] == 'not_evaluated'
    assert bounds['metrics']['outside_endpoints'] == 0


def test_bounds_use_configured_bed_shape_fallback(tmp_path):
    path = tmp_path / 'configured-bed.gcode'
    path.write_text(_START + _layer(.2, x=90, length=20) +
                    '; bed_shape = 0x0,10x0,10x10,0x10\n' + _END)
    result = verify_gcode(path)
    bounds = next(row for row in result['checks'] if row['check'] == 'bounds')
    assert bounds['status'] == 'fail'
    assert bounds['metrics']['outside_endpoints'] == 6


def test_an_arc_without_a_usable_centre_is_not_evaluated(tmp_path):
    text = _START + _layer(.2) + _layer(.4) + 'G1 X10 Y10\nG3 X20 Y10 I50 J0 E1\n' + _END
    floating = _verify(tmp_path, text)[0]['floating_extrusion']
    assert floating['status'] == 'not_evaluated'
    assert floating['metrics']['unsupported_motion_commands'] == 1


def test_one_line_width_support_boundary(tmp_path):
    checks, _ = _verify(tmp_path,_START+_layer(.2)+_layer(.4,x=10.4)+_END)
    assert checks['floating_extrusion']['status']=='pass'
    checks, _ = _verify(tmp_path,_START+_layer(.2)+_layer(.4,x=20)+_END)
    assert checks['floating_extrusion']['status']=='fail'


def test_modes_resets_retraction_and_relative_coordinates(tmp_path):
    text = 'G28\nM109 S220\nM190 S60\nG90\nM82\nG92 E0\nG1 Z.2\nG1 X10 Y10\nG1 X30 E1\nG1 E-4\nG92 E0\nG1 E5\nG91\nM83\nG1 Y.4\nG1 X-20 E1\n'+_END
    checks, result = _verify(tmp_path,text)
    assert result['stats']['filament_mm']==pytest.approx(2)
    assert checks['retraction']['metrics']['max_retract_mm']==5
    assert checks['e_mode_consistency']['status']=='pass'
    assert checks['floating_extrusion']['status']=='pass'


def test_thermal_homing_temperature_and_end_failures(tmp_path):
    checks, _ = _verify(tmp_path,'M83\nM104 S220\n'+_layer(.2))
    assert checks['homing_before_motion']['status']=='fail'
    assert checks['heat_before_extrude']['status']=='fail'
    assert checks['end_state']['status']=='fail'
    checks, _ = _verify(tmp_path,_START.replace('S220','S270')+_layer(.2)+_END)
    assert checks['temperatures']['status']=='fail'
    checks, _ = _verify(tmp_path,_START+_layer(.2)+_END,expect_nozzle_c=215)
    assert checks['temperatures']['status']=='fail'


def test_bounds_height_layer_and_fan_boundaries(tmp_path):
    text = _START+_layer(.2,x=90)+_layer(.6,height=.4)+_END
    checks, _ = _verify(tmp_path,text)
    assert checks['bounds']['status']=='fail'
    assert checks['layer_heights']['status']=='fail'
    text = _START+''.join(_layer(z) for z in (.2,.4,.6,.8))+_END
    checks, _ = _verify(tmp_path,text)
    assert checks['fan']['status']=='warn'
    checks, _ = _verify(tmp_path,text.replace(';Z:0.6','M106 S255\n;Z:0.6'))
    assert checks['fan']['status']=='pass'


def test_bridge_extrudate_height_does_not_replace_layer_pitch(tmp_path):
    text = _START+_layer(.2)+_layer(.4)+';TYPE:Bridge infill\n;HEIGHT:0.45\nG1 X35 E1\n'+_END
    checks, _ = _verify(tmp_path,text)
    assert checks['layer_heights']['status']=='pass'


def test_support_tower_detects_tall_slender_island(tmp_path):
    text = _START+''.join(_layer(round(.2*i,3),role='Support material',length=2) for i in range(1,121))+_END
    checks, result = _verify(tmp_path,text)
    assert checks['support_towers']['status']=='warn'
    assert checks['support_towers']['regions'][0]['height_mm']>20
    assert result['stats']['support_share']==1
    assert checks['floating_extrusion']['status']=='pass'


def test_bounded_synthetic_stream(tmp_path):
    path = tmp_path/'many.gcode'
    with path.open('w') as out:
        out.write(_START)
        for i in range(1,101):
            out.write(_layer(round(i*.2,3)))
            for j in range(500):
                out.write(f'G1 X{10+(j%2)*20} Y10 E.1\n')
        out.write(_END)
    start = time.monotonic()
    result = verify_gcode(path,nozzle_mm=.4,material='PLA')
    assert result['stats']['layers']==100
    assert next(r for r in result['checks'] if r['check']=='floating_extrusion')['status']=='pass'
    assert time.monotonic()-start<15


def test_interleaved_support_planes_do_not_erase_lower_object_layer(tmp_path):
    text = (_START+_layer(.2)+_layer(.3,role='Support material',x=60,length=2,height=.1)
            +_layer(.4)+_layer(.5,role='Support material',x=60,length=2,height=.2)+_layer(.6)+_END)
    checks, _ = _verify(tmp_path,text)
    # The object at .4 must stay supported by its .2 stratum, not only by the support
    # plane interleaved between them (the support lines themselves hang within the bed
    # drop allowance).
    floating = checks['floating_extrusion']
    assert floating['metrics']['classes']['hard']['by_type']['Perimeter']['total_floating_area_mm2'] == 0
    assert all(region['z_mm'] not in (.4, .6) for region in floating['regions'])


def test_configured_e_mode_mismatch_and_g90_precedence(tmp_path):
    text = _START+_layer(.2)+'; use_relative_e_distances = 0\n'+_END
    checks, _ = _verify(tmp_path,text)
    assert checks['e_mode_consistency']['status'] == 'fail'
    assert checks['e_mode_consistency']['metrics']['config_mismatches'] == 3
    text = _START+'G90\n'+_layer(.2)+'; use_relative_e_distances = 1\n'+_END
    checks, _ = _verify(tmp_path,text)
    assert checks['e_mode_consistency']['status'] == 'fail'
    assert checks['e_mode_consistency']['metrics']['config_mismatches'] > 0


def test_temperature_window_uses_deposition_target_not_standby(tmp_path):
    text = _START.replace('M109 S220', 'M104 S150\nM109 S220')+_layer(.2)+_END
    checks, _ = _verify(tmp_path,text,expect_nozzle_c=220)
    assert checks['temperatures']['status'] == 'pass'
    checks, _ = _verify(tmp_path,_START.replace('M109 S220','M109 S170')+_layer(.2)+_END)
    assert checks['temperatures']['status'] == 'fail'
    assert checks['temperatures']['metrics']['nozzle_c'] == [170]


def test_height_limit_includes_boundary_but_rejects_excess(tmp_path):
    checks, _ = _verify(tmp_path,_START+_layer(100)+_END)
    assert checks['max_height']['status'] == 'pass'
    checks, _ = _verify(tmp_path,_START+_layer(100.01)+_END)
    assert checks['max_height']['status'] == 'fail'


def _line(z,role,x0,y0,x1,y1,*,extrusion_height=None):
    extra = f';HEIGHT:{extrusion_height}\n' if extrusion_height is not None else ''
    return (f';LAYER_CHANGE\n;Z:{z}\n;HEIGHT:0.2\n;TYPE:{role}\n{extra};WIDTH:0.45\n'
            f'G1 Z{z}\nG1 X{x0} Y{y0}\nG1 X{x1} Y{y1} E1\n')


def test_short_anchored_bridge_passes_and_span_limit_is_configurable(tmp_path):
    base = (_line(.2,'Perimeter',10,10,10,14)
            +'G1 X15 Y10\nG1 Y14 E1\n')
    short = _line(.4,'Bridge infill',10,14,15,14)
    checks, _ = _verify(tmp_path,_START+base+short+_END)
    assert checks['floating_extrusion']['status']=='pass'
    run = checks['floating_extrusion']['metrics']['classes']['anchored']['max_run_mm']
    assert 0 < run < 5
    spans = checks['floating_extrusion']['metrics']['classes']['anchored']['backed_bridge_spans']
    assert spans['count'] > 0
    assert spans['worst_span']['anchor_count'] == 2
    missing_anchors = _line(.4,'Bridge infill',60,10,64,10)
    checks, _ = _verify(tmp_path,_START+base+missing_anchors+_END,max_unanchored_mm=2)
    assert checks['floating_extrusion']['status']=='fail'


@pytest.mark.parametrize('base_role,upper_role', [
    ('Internal infill','Solid infill'),
    ('Support material','Support material interface'),
])
def test_intentional_gap_spans_over_sparse_three_mm_lines_are_informational(tmp_path,base_role,upper_role):
    base = _line(.2,base_role,10,10,30,10)+'G1 X10 Y13\nG1 X30 E1\n'
    upper = _line(.4,upper_role,20,10,20,13)
    checks, _ = _verify(tmp_path,_START+base+upper+_END)
    floating = checks['floating_extrusion']
    assert floating['status']=='pass'
    info = floating['metrics']['classes']['gap_spanning']['by_type'][upper_role]
    assert info['total_floating_area_mm2']>0
    assert info['max_run_mm']>0
    assert floating['regions']==[]


def test_thick_extrudate_reaches_older_contact_interface_without_changing_plane_height(tmp_path):
    base = _line(.2,'Support material interface',10,10,30,10)
    intervening = _line(.4,'Support material',60,10,64,10)
    object_layer = _line(.6,'Perimeter',10,10,30,10,extrusion_height=.4)
    text = _START+base+intervening+object_layer+'; support_material_contact_distance = 0.15\n'+_END
    checks, _ = _verify(tmp_path,text)
    # The intervening support line hangs within the bed drop allowance; what matters is
    # that the thick object extrudate finds the earlier interface across its contact gap.
    assert checks['floating_extrusion']['metrics']['classes']['hard']['by_type']['Perimeter']['total_floating_area_mm2']==0
    assert checks['layer_heights']['status']=='pass'


def test_long_two_ended_bridge_warns_for_sag_but_never_fails(tmp_path):
    base = _line(.2,'Perimeter',10,10,10,14)+'G1 X42 Y10\nG1 Y14 E1\n'
    bridge = _line(.4,'Bridge infill',10,14,42,14)
    checks, _ = _verify(tmp_path,_START+base+bridge+_END)
    row = checks['floating_extrusion']
    assert row['status']=='warn'
    assert 'long bridge, expect sag' in row['note']
    assert row['metrics']['classes']['anchored']['max_unanchored_run_mm']==0
    assert row['metrics']['classes']['anchored']['backed_bridge_spans']['max_span_mm']>25
    checks, _ = _verify(tmp_path,_START+base+bridge+_END,anchored_bridge_warn_mm=40)
    assert checks['floating_extrusion']['status']=='pass'


def test_hard_float_run_threshold_can_fail_without_large_area(tmp_path):
    text = _START+_layer(.2)+_line(.4,'Perimeter',60,10,62.1,10)+_END
    checks, _ = _verify(tmp_path,text)
    row = checks['floating_extrusion']
    assert row['metrics']['worst_layer_area_mm2']<2
    assert row['status']=='fail'
    checks, _ = _verify(tmp_path,text,max_hard_run_mm=2.2)
    assert checks['floating_extrusion']['status']=='pass'


def _column(top, x0=10, x1=30):
    """A two-line Perimeter wall from the bed up to `top` (0.2 mm layers)."""
    out = ''
    for i in range(1, int(round(top / .2)) + 1):
        out += _line(round(i * .2, 3), 'Perimeter', x0, 10, x1, 10) + f'G1 X{x0} Y10.4\nG1 X{x1} E1\n'
    return out


@pytest.mark.parametrize('gap_mm, expected', [(0.8, 'pass'), (2.0, 'fail')])
def test_support_branch_may_start_over_support_base_within_the_drop(tmp_path, gap_mm, expected):
    # Organic branches split out of a merged hollow outline: the new wall starts over the
    # filled support base a few layers down. Within 1.5 mm that is backed; higher is air.
    base = _line(2.4, 'Support material', 10, 10, 30, 10) + 'G1 X10 Y10.4\nG1 X30 E1\n'
    z = round(2.4 + gap_mm, 3)
    branch = _line(z, 'Support material', 12, 10.2, 28, 10.2)
    checks, _ = _verify(tmp_path, _START + _column(2.2) + base + branch + _END)
    assert checks['floating_extrusion']['status'] == expected, checks['floating_extrusion']['note']


_SEQUENTIAL = '; complete_objects = 1\n; extruder_clearance_radius = 20\n; extruder_clearance_height = 5\n'


def _object(name, x, top, layers=None):
    """A labelled 10 mm square column at (x, 40) printed from the bed to `top`.

    Like PrusaSlicer, it travels to the object at the previous height, then descends."""
    out = ''
    for i in layers or range(1, int(round(top / .2)) + 1):
        z = round(i * .2, 3)
        out += (f'; printing object {name} id:0 copy 0\n;LAYER_CHANGE\n;Z:{z}\n;HEIGHT:0.2\n'
                f';TYPE:Perimeter\n;WIDTH:0.45\nG1 X{x} Y40\nG1 Z{z}\nG1 X{x+10} Y40 E1\n'
                f'G1 X{x+10} Y50 E1\nG1 X{x} Y50 E1\nG1 X{x} Y40 E1\n'
                f'; stop printing object {name} id:0 copy 0\n')
    return out + f'G1 Z{round(top + .4, 3)}\n'


def _sequential(tmp_path, body):
    checks, _ = _verify(tmp_path, _START + body + _END + _SEQUENTIAL, detail=True)
    return checks['sequential_clearance']


def test_sequential_objects_spaced_beyond_the_clearance_in_ascending_height_pass(tmp_path):
    row = _sequential(tmp_path, _object('low', 10, 2) + _object('high', 60, 4))
    assert row['status'] == 'pass', row['note']
    assert [o['object'].split()[0] for o in row['metrics']['objects']] == ['low', 'high']


def test_sequential_hotend_passing_a_finished_object_inside_the_radius_fails(tmp_path):
    row = _sequential(tmp_path, _object('first', 10, 2) + _object('second', 35, 4))
    assert row['status'] == 'fail'
    hit = row['regions'][0]
    assert hit['kind'] == 'extruder' and hit['finished_object'].startswith('first')
    assert hit['clearance_mm'] < 20


def test_sequential_object_taller_than_the_gantry_printed_first_fails(tmp_path):
    row = _sequential(tmp_path, _object('tall', 10, 8) + _object('short', 70, 2))
    assert row['status'] == 'fail'
    assert row['metrics']['gantry_collision_moves'] > 0
    assert row['regions'][0]['kind'] == 'gantry'


def test_sequential_flag_with_interleaved_objects_fails(tmp_path):
    body = (_object('a', 10, .2, layers=[1]) + _object('b', 70, .2, layers=[1])
            + _object('a', 10, .4, layers=[2]))
    row = _sequential(tmp_path, body)
    assert row['status'] == 'fail' and row['metrics']['interleaved']


@pytest.mark.parametrize('seed', range(40))
def test_raster_shortcuts_equal_the_whole_grid_operations(seed):
    """Against the dilation and the distance map over the whole grid that they replaced."""
    random = np.random.default_rng(seed)
    shape = tuple(random.integers(3, 70, size=2))
    cells = random.random(shape) < random.choice([0, .002, .03, .4])
    # Radii up to those of a 10 mm wide line, which can be larger than the grid.
    radius_squared = int(random.choice([0, 1, 2, 4, 5, 9, 27, random.integers(0, 650)]))
    n = math.ceil(math.sqrt(radius_squared))
    y, x = np.ogrid[-n:n+1, -n:n+1]
    np.testing.assert_array_equal(
        gcode_check._grow(cells, gcode_check._disk(radius_squared)),
        ndimage.binary_dilation(cells, structure=x*x + y*y <= radius_squared))
    np.testing.assert_array_equal(gcode_check._grow(cells, range(8, -1, -1)),
                                  ndimage.binary_dilation(cells, iterations=8))

    iy, ix = (random.integers(0, size, size=300) for size in shape)
    width = random.choice([.2, .42, .45, .7, 1.1, 10.0], size=300).astype(np.float32)
    limit = width + gcode_check._RES * 0.5
    distance = (ndimage.distance_transform_edt(~cells) * gcode_check._RES if cells.any()
                else np.full(shape, np.inf))
    np.testing.assert_array_equal(gcode_check._beyond(cells, iy, ix, limit), distance[iy, ix] > limit)


def test_plain_moves_read_the_same_as_any_other_spelling(tmp_path):
    moves = ['G1 X10 Y10. F9000', 'G0 X12.5 Y-.5', 'G1 X20 Y10 E1', 'G1 Y11 E.25', 'G1 E-0.8 F2100', 'G1',
             'G1 X30 Y30 Z.4 E1.25 F1800', 'G1 F600']
    models = []
    for name, spell in (('plain', str), ('spelled', lambda move: move.lower() + ' ; note')):
        assert bool(gcode_check._MOVE.fullmatch(spell(moves[0]) + '\n')) == (name == 'plain')
        path = tmp_path / f'{name}.gcode'
        path.write_text(_START + ''.join(spell(move) + '\n' for move in moves) + _END)
        model = parse_gcode(path, track_objects=True)
        models.append((model.filament_mm, model.retract_mm, model.by_type_mm, model.moves,
                       [(layer.z, layer.segments.tolist()) for layer in model.layers]))
    assert models[0] == models[1]
    assert len(models[0][4]) == 2
