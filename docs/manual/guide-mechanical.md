# Guide: Mechanical

```text
MACHINE DESIGN — bolts, welds, shafts, keys, gears, bearings, springs, fatigue

Tools: bolt_select / machine_calc / gear_check / bearing_life.
Never quote a bolt size, torque or safety factor from memory: run the calculator.

  bolt_select(top_thickness_mm, bottom_thickness_mm, tension_n, shear_n, ...)
    Which bolts, how many, how long, the torque and a shopping list. Loads are for
    the whole joint. more={...} takes the rest: tilt_nm, twist_nm, pattern,
    load_type 'repeated', service 'permanent', lubrication, series 'inch', count.

  machine_calc()                 lists the 21 calculators
  machine_calc('shaft')          lists its inputs, units, choices and defaults
  machine_calc('shaft', {...})   runs it
    bolted_joint checks a joint that exists: yield, separation, slip, bolt shear,
    bearing, tear-out, crushing, fatigue, thread stripping, tightening scatter.
    bolt_torque turns torque into preload and back.

WELDS
  fillet_weld sizes a corner weld, butt_weld checks plates welded edge to edge,
  weld_fatigue gives the life under repeated load. All of them use the strength that
  is left beside the weld. weld_haz shows it: 6061-T6 aluminum keeps about 40 %, mild
  steel all of it. Where it is an estimate the result says so; pass that on.
  On the real parts: run_fea_contact(welds=...).

HOW TO WORK
  1. Get the load. If the user cannot say, estimate it from weights, pressure or
     motor torque and say so. safety_factor tells which margin to ask for.
  2. Run the calculator. Read verdict, headline, then the lowest safety factor.
  3. On fail or marginal, apply the check's own fix text and run again.
  4. Give the user the answer, the torque, the assumptions and the warnings.
     steps holds every equation with its numbers and textbook source.
  5. For real part shapes, confirm a bolted joint with run_fea_contact(bolts=...).
     The calculator assumes the pull acts in line with the bolt, so in the FEA a bolt
     usually gains no more than that, and much less when the pull is spread over a wide
     part. If it gains clearly more, the parts are prying: trust the FEA.

GEAR TEETH AND BEARINGS WITH YOUR OWN FACTORS (to model the teeth:
cad_guide('spur_gear')). machine_calc('gear_pair') and ('bearing_select') need fewer.

  gear_check(Wt, module, face_width, pitch_diameter, J, I, ...)
    AGMA 2001 bending + contact (pitting) stress for spur gears.
    Returns sigma_bending_MPa, sigma_contact_MPa, SF_bending, SF_contact.
    J (bending geometry factor) and I (contact geometry factor) are required inputs
    from AGMA 908 charts or textbook tables (not bundled — cite your source).
    Default Cp=191 MPa^0.5 (steel/steel, Shigley's Table 14-8).
    Supply allowable_bending_stress (S_t) and allowable_contact_stress (S_c)
    to get safety factors; omit for stress-only output. Read notes: factors left out count
    as 1, the best case. Compare SF_contact_load, not SF_contact, with SF_bending.
    Give mate_teeth (the larger gear) for the contact ratio and a tooth interference check of
    standard 20 degree teeth. Scuffing and the lubricant film are never checked.

  bearing_life(C, Fr, Fa, n_rpm, bearing_type, ...)
    ISO 281 L10 life: L10h = 10^6/(60n) * (C/P)^p.
    C = dynamic load rating (N) — supply from manufacturer datasheet.
    With an axial load Fa give X and Y from the datasheet, or C0 (static rating, N) of a
    deep-groove ball bearing to have them computed. Without either no life is returned.
    load_basis in the answer says how Fa was counted.
    The parts catalog (bearing:ISO 15:*) carries bore/od/width only — no C.
    Never fabricate C; if unknown, ask the user or mark the field TBD.
    bearing_type: 'ball' (p=3) or 'roller' (p=10/3).

All of these are preliminary estimates, not certified analysis.
Reference: Shigley's Mechanical Engineering Design, 10th ed.
```

