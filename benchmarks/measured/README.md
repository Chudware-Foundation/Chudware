# Comparisons with measured parts

Published tests of real parts, with their numbers and source, and a script for each that solves the same part with
Chudware and prints both side by side. Use them to see how close the solver comes to a measurement, and as a pattern
for tests of your own.

```bash
python -m benchmarks.measured.twisted_plates      # about a minute
python -m benchmarks.measured.notched_sheets      # about five minutes
python -m benchmarks.measured.bent_plate          # less than a minute
python -m benchmarks.measured.bolted_beams        # about two minutes
python -m benchmarks.measured.lap_joint_beam      # about eight minutes
python -m benchmarks.measured.bolted_cap          # about six minutes
python -m benchmarks.measured.shaken_plate        # about three minutes
python -m benchmarks.measured.sandwich_panels     # about four minutes, and 16 GB of memory
python -m benchmarks.measured.angled_fibres       # a few seconds
python -m benchmarks.measured.facing_wrinkling    # about a minute
python -m benchmarks.measured.local_buckling      # about half an hour
python -m benchmarks.measured.thin_cylinders      # about 35 minutes
```

The first two and the last two take `--quick`. Run all of them from the root of the checkout, in the environment of
[Build and test](../../.github/CONTRIBUTING.md), with a built engine. The first three, `facing_wrinkling` and `thin_cylinders` lay out their elements
themselves, so they judge the solver and not the mesher. The others build their parts with the CAD tools and let Chudware mesh them.

## What is here

| Test | Measured | Difference of Chudware |
|---|---|---|
| [Twisted plates](twisted_plates.json), [NASA RP-1150](https://ntrs.nasa.gov/citations/19860001112): 20 machined aluminium plates held at one end, in two laboratories | 162 natural frequencies | Half of them within 6.5 %, nearly all too high. The report's best calculation differs from the measurements in the same way, and from ours by about 1 % |
| [Notched sheets](notched_sheets.json), [NACA TN 2566](https://ntrs.nasa.gov/citations/19930083288): 6 aluminium sheets with notches or fillets, pulled until they yielded at the root | Stress at the root from strain gauges, 6 elastic and 31 yielding | Elastic: +5 to +6 % at the notches, −5 and −8 % at two fillets, +14 % at the widest fillet. Yielding: within 2.5 % for 29 of 31 loads, at most 5.2 % |
| [Bent plate](bent_plate.json), [NACA TN 740](https://ntrs.nasa.gov/citations/19930081505): an aluminium plate of 55 × 55 × 1.06 inches with an 8 inch hole, bent over rollers | Stress at 14 places on both faces, and how far the plate sinks | Highest stress, at the edge of the hole: +3 to +5 %. Farther out +1 to +22 %. Stress across the span 25 to 39 % low. Movement +6 % |
| [Bolted beams](bolted_beams.json), [SAND2018-11908C](https://www.osti.gov/servlets/purl/1573568): two steel beams bolted together at both ends, hung free, and each beam alone | 5 frequencies of each beam, 8 of the pair | Each beam: −1.8 to −2.2 %. The pair, with the modulus that fits the single beams: within 0.7 % for the five modes that hardly work the joint, −4.2 to −4.8 % for the three that do. With the pads joined all over those three read +1.5 to +2.9 % |
| [Bar with a lap joint](lap_joint_beam.json), [Lacayo and others](https://orbi.uliege.be/bitstream/2268/333933/1/Lacayo2019.pdf) and [SAND2017-0777J](https://www.osti.gov/servlets/purl/1429623): a square steel bar of 721 mm joined in its middle by three bolts, and one in one piece, hung free | 3 bending frequencies with the joint, 6 frequencies in one piece, and how strongly the far end of the jointed bar swings under a force | One piece: bending within 0.3 %, torsion −1.5 %. With the joint, nothing fitted: −2.0, −0.8 and −1.6 %. With the faces joined all over +21, +7 and +4 %. Beside the first resonance the bar swings as measured (0.49 against about 0.4 g/N, 0.63 against about 0.7). At the resonances 5.7, 32 and 15 g/N against 5.65, 31 and 7.6. The third is twice too high; the models of the paper read it far too high as well, and its authors do not know why |
| [Bolted cap](bolted_cap.json), [NASA/TM-2004-213282](https://ntrs.nasa.gov/citations/20040171461): a steel cap on a spacer, held by one bolt and pulled at its rim | Force in the bolt at 7 pairs of preload and load, from strain gauges in the bolt | At the two higher preloads −1.5 to +0.6 %. At the low preload −1.5, −4.6 and −6.9 % as a growing load opens the joint |
| [Shaken plate](shaken_plate.json), [NASA CR-164079](https://ntrs.nasa.gov/citations/19810011936): an aluminium plate of 12 × 8 × 1/16 inches in a frame, shaken at random from 0 to 2000 Hz | Acceleration at its middle: four resonances with their share of the shaking, and two frequencies where the middle stands still | With rigid edges every frequency is 7 to 13 % high. With the plate made softer until the first still frequency fits: the second +0.1 %, the resonances +0.2 to +5.9 %. All the shaking together −0.9 %, the four resonances alone −26 to +31 % |
| [Sandwich panels](sandwich_panels.json), [NASA TN D-3549](https://ntrs.nasa.gov/citations/19660024166): square panels of 36 inches with aluminium facings and an inch of core, free at all edges | 3 frequencies each of two honeycomb panels and one foam panel | Honeycomb: −1.7 to +3.3 %. Foam: +8, +24 and +12 %, where a calculation without shear in the core is 79 to 105 % high |
| [Angled fibres](angled_fibres.json), [NASA TP-1082](https://ntrs.nasa.gov/citations/19780008155): carbon fibre strips cut at nine angles to their fibres and pulled until they broke | Stress at which each strip broke | From 30 to 75 degrees, the independent part: 5 to 10 % low, on the safe side. At 5, 10 and 15 degrees +10, −22 and −6 %. With each direction judged alone it would promise up to 27 % too much at 30 degrees |
| [Wrinkling facings](facing_wrinkling.json), [NASA TP-1785](https://ntrs.nasa.gov/citations/19810007613): nine honeycomb panels with thin carbon fibre facings, pressed until these wrinkled | Compression at failure, with cores of 12.7, 19 and 25.4 mm | What Chudware calls safe is 31 to 34 % below the average and 24 to 33 % below the weakest panel of each kind. It is a design rule, so it has to lie below |
| [Walls of columns](local_buckling.json), [NACA ARR L6C19](https://digital.library.unt.edu/ark:/67531/metadc62232/): 111 short aluminium columns of 43 sizes with H, Z and channel sections, pressed until their walls buckled and then until they failed | Stress at both | Below 40 ksi, where the metal is elastic: +2 to +11 %. `design_load_factor` for all sizes: −18 to +11 % against buckling, and at least 10 % below the failure of each |
| [Thin cylinders](thin_cylinders.json), [NACA Report 473](https://archive.org/details/NASA_NTRS_Archive_19930091547): 45 cylinders of aluminium sheet with walls of 1/333 to 1/1415 of their radius, pressed between bulkheads until they collapsed | Highest compression of each | A perfect cylinder would carry 2.1 to 4.4 times what the weakest of each size did. `design_load_factor` is below the weakest of every size, by 8 to 50 % |

What to know before quoting these:

- **The plates' fixture gives way.** The calculation holds the end perfectly rigid. A real clamp does not, so measured
  frequencies are lower, most for short thick plates (first bending 14–17 %) and for bending in the plane of the plate
  (11–24 %, and far more on the short thick plate, where the fixture seems to move with it). In the long plates, torsion
  depends little on the clamp, and there the difference is 3–7 %, apart from one mode. The report does not print the measured modulus, which
  shifts every frequency alike.
- **The gauges were not where the stress is largest.** The fillet gauges sat 10 degrees round the curve. There the
  stress changes quickly along the edge: 13 % between the gauge and the peak on the sharpest fillet. The scripts read
  the stress where the gauge was. Two sheets had the gauge on the face beside the edge, where the stress is lower than on
  the edge itself; the report does not say how far, so that is left in the difference.
- **The rollers did not press evenly on the bent plate.** It was warped, and in places the rollers did not touch it. The measured
  stresses across the middle add up to only 93 % of the moment, so a right calculation reads 7 % high on average there. The stress across the
  span depends on how the rollers hold the plate flat; the textbook formula that the report compares with misses it to the same side, by about 10 to 30 %.
  Holding the supports straight or the loads straight makes 1 % at the hole. One gauge at the hole's edge read 6200 psi where
  the report takes 6750 from its other readings, and so does the figure above.
- **A yielding stress says little about strain.** Past yield this alloy's curve is almost flat, so 1 % in stress is
  roughly 10 % in strain.
- **A bolted joint lies between two calculations.** With `bolts` the faces are joined only where the bolts press them
  together, in a ring of 14.7 mm radius here. A separate calculation of a flat plate under a washer gives 14.7 to
  15.1 mm. The real faces were not flat: the report measured them and found that they also touch farther out, which makes
  the joint stiffer. Joining the faces all over makes it too stiff. All three modes that work the joint were
  measured between the two. `run_fea_modal` gives both, the second as `joint.joined_hz`.
- **The bar's bolts were not weighed.** The paper gives no weight, so 28 g for each with its nut and washers is worked out from their size.
  Without any weight the frequencies would be 1.8, 0.5 and 1.7 % higher, as near to the measurement from the other side. So the comparison is
  good to about 2 % and not better. The shaker's rod and six small accelerometers are left out. The material values are those that the authors fitted
  to one loose half. They fit the bar in one piece as well, which was measured in an earlier test.
- **The beams' width and holes are not in the report.** The width follows from the weight and from two other values that
  agree; `bolted_beams.json` says how. The modulus of the pair was fitted to the single beams, as the report did, so
  only the pair tests the joint. The weight of each bolt sits half at either end, where head and nut are. Placed in the
  middle at first, it made the twisting mode read 1.7 % higher.
- **What the load adds to a bolt is known less well than its force.** In the bolted cap the load added 48 to 684 pounds
  to a preload of 1900 to 5300. Of that small part the calculation gives 60 to 76 % at the low preload and in the middle, and 117 to 133 % at
  the high one. Elements of 2.5 mm instead of 4 mm change it by 4 %. Real faces touch at their high spots first and give way more
  when they are pressed lightly. That would send more to the bolt at a low preload, and `bolts` does not know it. For a bolt that has to last many load cycles, that part is what
  counts, so keep a margin of two on it or measure it.
- **The cap's sizes come from a drawing.** The report prints the shapes to scale without all their dimensions. They were read from
  the drawing, with the known height of the spacer as the measure; `bolted_cap.json` says which.
- **How hard the plate was shaken is known only roughly.** The report gives the whole input, 0.60 g², and draws its spectrum
  without a scale. It is taken as even here, but it dips and rises near each resonance. That, the damping (0.15 to 0.46 %, measured to
  two digits) and an accelerometer of unknown weight decide how strong each single resonance is, so expect no better than
  30 % there. The report's own calculation from the measured input differs from its measurement by 9 to 26 % in g. That the
  whole comes out within 1 % is partly chance: errors of both signs cancel. The two frequencies where the middle
  stands still depend on none of the three, and are the sharpest test here.
- **The cores' stiffness was not measured.** That of the honeycombs is calculated from the size and wall of their cells, so nothing was fitted.
  The report gives the foam's shear modulus only as about 500 psi, for one of its two foams; the other is left out. A softer foam would fit better, but no
  single value fits all three frequencies. With `--size 30` the script needs far less memory and reads up to 2 % higher.
- **The fibre strips were one for each angle.** So nobody knows how far a second strip would have differed, and the strengths of
  a ply scatter widely. The authors think that the one at 5 degrees broke too early. The strengths along and across the fibres are those of the
  strips at 0 and 90 degrees, which therefore fit by themselves. The tabs at the ends held the real strips straight and the calculation lets them shear freely.
- **The columns' walls were not flat, and most of them yielded.** The yield strength of 58.3 ksi is close to where the thicker ones buckled, so
  their elastic load factor alone says little: it reads up to 2.6 times the test. The calculation holds both ends rigidly and has rounded inner
  corners, and both raise its load a little. A wall that has buckled goes on carrying: the thinnest ones failed at nearly twice the load.
- **The thin cylinders test the calculation more than the rule.** Chudware lowers the load of a thin wall by a rule of NASA that was drawn from tests of
  many laboratories, and these may well be among them. So the comparison shows that the wall is found, measured and judged rightly from the
  elements up, and not that the rule holds for tests it has never seen. The values were read from printed figures, to about 2 to 5 %. The shortest
  cylinder, a quarter of its radius long, carried twice its design load: its ends hold it, and the rule does not count that.
- **The script lays out the elements of the thin cylinders itself.** Chudware's own mesher does a plain tube this thin: for a wall of 1/455 of the
  radius and the automatic size it gives a perfect load of 13.3 and a design load of 4.5 (times 10⁻⁴ of the modulus), where the script gives 13.7 and 4.6.
  A tube with end rings, flanges or holes is still refused or takes very long when its wall is that thin.
- **These are test pieces, not your part.** They show how well the equations describe simple metal parts. They say
  nothing about your loads, joints, material or supports.

## Adding a test of your own

1. Test something simple first: one part, one material, one kind of load. Hang it from soft cords to measure
   frequencies, because a part that nothing holds has no clamp to guess. Weigh it and measure its size.
2. Predict the result before you test, and write down what difference you would accept.
3. Write a `.json` like the ones here: the source, who measured, with what instrument and how repeatable; the size and
   the material, and where its values come from (a certificate and a coupon from the same bar are worth far more than a
   handbook); how the part was held and loaded; and the values as they were read, also those that disagree.
4. Write a script that solves it. For a part of your own use its CAD file and the tools `run_fea_static` and
   `run_fea_modal`, so that the mesh is judged too, and repeat with smaller elements.
5. Report every point. Do not tune the modulus or the supports until the numbers match and then call the match a test:
   a tuned model needs a second test that it has not seen.

Only add data that may be passed on. Copy measured values and name the source; do not copy text, drawings or pages.

## Other published tests worth adding

None of these has been compared yet.

| Test | Why | What is missing |
|---|---|---|
| [Tribomechadynamics benchmark](https://arxiv.org/abs/2403.07438), a thin panel bolted to a frame; drawings and CAD at [doi 10.18419/darus-3147](https://doi.org/10.18419/darus-3147) | Frequencies of a bolted assembly: 101 and 191 Hz | The licence of the CAD files; the contact faces are inclined, so tightening the bolts bends the panel |
| [Jim Beam](https://ntrs.nasa.gov/citations/20180001306), three aluminium plates and six screws, hung free | Ten frequencies in two laboratories, no clamp | Its dimensions; they are not in the report |
