# Corrections that changed simulation results

Faults that gave a wrong number, or a pass that was not earned, in the structural, vibration, heat and flow solvers. If a
decision rests on a study from an affected version, **run it again**. The app, the assistant and the report mark a result
that comes from an older solver. "After 0.4.2" means the first release after that one.

This list starts with 0.4.0. Later corrections are added in the change that makes them, with what was wrong, by how much
and on which side.

| Study | What was wrong | Which way | Affected | Corrected in |
|---|---|---|---|---|
| Static, contact | The stress at a fixed face did not count for the peak and the safety factor | Unsafe: peak up to 27 % too low | 0.4.0 and older | 0.4.1 |
| All structural | Linear elements were the default. On the default mesh they read stress 34 to 75 % too low | Unsafe | 0.4.0 and older | 0.4.1, quadratic by default |
| All structural | A peak on a loose element, or a part that moved farther than its own size, still gave a safety factor | No meaning | 0.4.0 and older | 0.4.1 |
| All structural | The mesh cut corners and the rims of bores. A bore under pressure could lose 5 % of its load | Unsafe | 0.4.0 and older | 0.4.1 |
| Contact | Pairs that overlap could be left out when the search ended | Either | 0.4.0 and older | 0.4.1 |
| Yielding | The stress shown at a surface that yields could pass the yield limit: 318 MPa for a limit of 250 | Safe. The movement was right | 0.4.0 and older | 0.4.1 |
| Fatigue | A part that yields on the first load could get an endless life | Unsafe | 0.4.0 and older | 0.4.1 |
| Vibration response | A list of frequencies of your own could step over a resonance, and a limit could pass although the input went past the solved modes | Unsafe | 0.4.0 and older | 0.4.1 |
| Buckling | The pressure around a tube or tank kept its direction as the wall moved | Unsafe: up to a third too high | 0.4.1 and older | 0.4.2 |
| Contact | Rollers and symmetry planes were left out beside parts that rest on others | Either | 0.4.1 and older | 0.4.2 |
| Buckling | A load that stands above its face counted as if it were on it: 3.3 times too high for one column length | Unsafe above the face, safe below it | 0.4.2 and older | after 0.4.2 |
| Contact | The stress under a round contact, where the two meshes differ | Safe: up to twice too high | 0.4.2 and older | after 0.4.2 |
| Contact | The highest contact pressure on the default mesh | Unsafe: 48 % too low, now 13 % with a warning | 0.4.2 and older | after 0.4.2 |
| Glued parts | The stress at a joint of two unlike meshes | Either: up to 50 % | 0.4.2 and older | after 0.4.2 |
| Fatigue with contact | Only the two ends of the cycle counted, not the loads at which parts begin or stop touching | Unsafe: a life could be too long | 0.4.2 and older | after 0.4.2 |
| Fatigue | The life at a fixed face fell with every finer mesh: 71,600, then 29,000 cycles, where theory gives 75,400 | Safe | 0.4.2 and older | after 0.4.2 |
| Yielding | The load at which a thin bent part collapses | Unsafe: up to 8 % too high | 0.4.2 and older | after 0.4.2 |
| Heat over time | A part that cools could show a peak 20 °C above its start, and the peak of a short pulse could read 12 % too low | Unsafe for the pulse | 0.4.2 and older | after 0.4.2 |
| Modal | One of several equal modes could be missing without a word: the twentieth of twenty equal arms read 781 Hz, not 393 | Unsafe | 0.4.2 and older | after 0.4.2 |
| Modal, vibration, buckling | A mass or an off-face load on a wide face was tied to points that did not cover it evenly: the second frequency of a plate with 3 kg on it read 1.3 % too high | Either | 0.4.2 and older | after 0.4.2 |
| Vibration response | Random vibration used Miles' equation: at the tip of a beam 38 % too little at 10 Hz, five times too much at 3000 Hz | Either | 0.4.2 and older | after 0.4.2 |
| All with a yield strength | A material without one was given 250 MPa | Either | 0.4.2 and older | after 0.4.2 |
| All with fixed faces | On coarse elements the stress read at a clamp was cut down to the highest node | Unsafe: up to 12 % too low | 0.4.1, 0.4.2 | after 0.4.2 |
| Butt welds | Bending through the plate did not count for the stress in the weld: 9 MPa where it carried 180 | Unsafe | 0.4.2 | after 0.4.2 |
| Bolts | Bending in a bolt was left out, and a joint that opened all round was refused | Unsafe where parts tilt or slide over each other | 0.4.2 | after 0.4.2 |
| All with fixed faces | The stress at the edge of a clamped plate was read on a straight line, where the bending follows a curve | Unsafe on coarse elements: up to 11 % too low | 0.4.1, 0.4.2 | after 0.4.2 |
| All with fixed faces | The bending at the clamped end of a tube dies out before the lines that read the stress at a clamp begin | Unsafe: 7 % too low for a 2 mm wall and 13 % for a 4 mm wall at 30 mm diameter, without a warning, also in vibration studies | 0.4.2 and older | after 0.4.2 |
| Bolts | Near a clamp, the stress that a bolt squeezes into the part could be reported at the clamp, in the values without the squeeze | Safe: up to about 80 % too high in test joints, with a large stated mesh error | 0.4.2 and older | after 0.4.2 |
| Bolts | The mesh was no finer under a head or nut than elsewhere, so the stress beside it was coarse | Unsafe: about 5 % too low in a test joint, within the stated mesh error | 0.4.2 and older | after 0.4.2 |
| All structural | A plain plate got one element through its thickness on the automatic mesh | Unsafe: a clamped edge read 5 to 7 % too low, with a warning | 0.4.2 and older | after 0.4.2 |
| Bolts | A joint that opened at one bolt could pass, because the clamp left at the others was added to it | Unsafe | 0.4.2 | after 0.4.2 |
| Glued parts, contact | A joint between two bodies that do not meet was left out, and only a list in the result said so | Unsafe | 0.4.2 and older | after 0.4.2 |
| Yielding | With a yield strength of its own in the yielding law, stress and safety factor followed the one of the material | Either | 0.4.2 and older | after 0.4.2 |
| Wind tunnel | The run could stop before vortices had grown behind a body: the drag of a long bar at Re 100 read 9 % too low | Unsafe | 0.4.2 and older | after 0.4.2 |
| Modal, buckling | Parts of thin walls with sharp inner corners, on the default mesh. The stated mesh error covered it | Unsafe: frequencies up to 1.6 %, buckling loads up to 1.6 % too high | 0.4.2 and older | after 0.4.2 |
| Buckling | Near yielding the result gave two limits, buckling and yield, as if each held alone. `design_load_factor` now joins them | Unsafe where the stress is even: up to a third too high where both limits are equal. Where the yield limit came from a small peak of stress, it was too low instead | 0.4.2 and older | after 0.4.2 |
| Buckling | The load of a thin curved wall is that of a perfect one, and the result did not say so | Unsafe: at a radius of 100 walls tests went down to 0.58 of it for cylinders in compression and to a seventh for domes | 0.4.2 and older | after 0.4.2 |
| Buckling | `design_load_factor` counted yielding only in the shapes that were found. A stocky limb that yields beside a slender one that buckles first was missed | Unsafe: 4.3 times too high for a thick and a thin post on one base | 0.5.0 and older | after 0.5.0 |
| Buckling | A load beside the axis of a slender part bends it more than in proportion. `yield_load_factor` and `design_load_factor` went by the stress of the straight part | Unsafe: for steel posts first yield up to 44 % and collapse up to 53 % too high | 0.5.0 and older | after 0.5.0 |
| Static | The safety factor is that of the stress in a part that stays straight. For a slender part that is pressed hard it was given without a word about buckling | Unsafe: a steel post of 20 x 20 x 300 mm read 1.22 under 1.1 times the load at which it buckles. Now the load factor of buckling stands beside it, and no safety factor is given at or above that load | 0.5.0 and older | after 0.5.0 |
| Buckling, static | Thin curved walls with holes, cones and domes got elements far wider than the wall is thin. With a radius of 200 walls the buckling load read up to 6 % too high, and thinner ones had no mesh or no answer. With elements set to 12 times the wall, movement read 15 % and stress 11 % too low | Unsafe. The stated mesh error covered the first, not the last | 0.5.0 and older | after 0.5.0 |
| Static and all structural | A load or support on a cone that narrows along its own axis was refused: "resolved to 0 mesh nodes" | No result | 0.5.0 and older | after 0.5.0 |
| Static, fatigue | Parts of thin walls with sharp inner corners, on the default mesh | Unsafe: movement up to 2.5 % and stress away from the corner up to 10 % too low. The marked stress in the corner itself has no limit and now reads higher | 0.4.2 and older | after 0.4.2 |
| Modal | A mass was tied to 250 nodes of its face, and between them the metal gave way, more on a finer mesh. With 50 kg on a steel cube of 60 mm the frequency of its twist read 2325 Hz, not 2487 | Too low: up to 6.5 % for this cube, next to nothing on a small face. The same in a part that turns | 0.4.2 and older | after 0.4.2 |
| Bolts | What a load adds to a bolt went through 150 nodes under its head, and the metal gave way between them | Unsafe: the swing of the stress in the thread 4 % and the bending of the bolt 5 to 11 % too low, so the thread lasts up to a fifth less. Strength changes by 0.1 % | 0.4.2 and older | after 0.4.2 |
| All structural | A finer mesh setting could leave one layer of elements in a wall that had two on a coarser one | Unsafe: frequencies 1.2 % higher instead of lower | 0.4.2 and older | after 0.4.2 |
| All with loads or supports on faces | A round face with a hole or slot in it was known by 256 points, and parts of a large one lay too far from all of them. Of a tube of radius 100 with a hole, 79 % was loaded | Either way: that tube moved 2.7 times as far as it should. The result warned that the pressure covered less than the face | 0.4.2 and older | after 0.4.2 |
| All with loads or supports on faces | On a wall thinner than about a seventh of the element size, a load or support on one side also took the other side | Unsafe: a pressure acted on both sides and mostly cancelled. The result warned that it covered more than the face | 0.4.2 and older | after 0.4.2 |
| Contact and bolts | A slender part of an assembly that buckles got a safety factor from its stress alone, with no word about buckling | Unsafe: at the load that buckles a bolted post the result gave a safety factor and no warning | 0.4.2 and older | after 0.4.2 |
| Bolted contact | The pull of a thin cover that stretches as it sags was missing from the friction that its bolted faces need | Unsafe: a lid of 1 mm had a slip safety factor of 7.5 that is 1.2 | 0.4.2 and older | after 0.4.2 |
| Static with yielding metal | A slender part that buckles got a safety factor and the words "the part carries this load" | Unsafe: 1.9 for a post of 300 mm that EN 1993-1-1 lets carry 0.9 times the load | 0.4.2 and older | after 0.4.2 |
| Static with bolts | The peak stress could be that of a sharp edge that the load bends a part over. It has no limit and follows the mesh | Mostly too low a safety factor, and a stated mesh error of 37 to 120 % | 0.4.2 and older | after 0.4.2 |
| Static with contact | A part that buckles before a gap closes and another part helps it got a safety factor without a warning | Unsafe: 8.3 for a post that gives way at 0.38 times the load | 0.4.2 and older | after 0.4.2 |
| Static with contact and friction | A slender part that buckles got a safety factor and no warning | Unsafe: 6.8 for a post that gives way at 1.2 times the load once its ends slide | 0.4.2 and older | after 0.4.2 |
| Fatigue | A part that the load pulls and then pushes got a life although the push buckles it | Unsafe: a life for a post that gives way at 0.65 times the push | 0.4.2 and older | after 0.4.2 |
| Static with bolts and friction | The pull of a thin cover that sags did not count for the friction that its bolted faces need | Unsafe: a safety against sliding of 29 for a lid that slides at 0.8 times the load | 0.4.2 and older | after 0.4.2 |
| Static with yielding metal | A thin sheet that stretches got no warning and no pull on its supports | Unsafe for what holds the sheet: 863 N of pull for a strip of 20 x 1 mm were not shown | 0.4.2 and older | after 0.4.2 |
| Static with a temperature | A thin sheet that stretches got no warning and no pull on its supports | Unsafe for what holds the sheet: a warm strip pulls with 676 N where the result had a push of 344 N | 0.4.2 and older | after 0.4.2 |
| Static with contact and no bolts | A thin sheet that stretches got no warning and no pull on its supports | Unsafe for what holds the sheet: 824 N for a strip of 20 x 1 mm that a block presses on with 100 N | 0.4.2 and older | after 0.4.2 |
| Frequencies under a steady load | A thin sheet that the load stretches read as if it did not, without a warning | 39 % too low for a strip of 100 x 20 x 1 mm under 0.1 MPa (546 Hz for 894), and 60 % too low for a warm one | 0.4.2 and older | after 0.4.2 |
| Contact, with bolts or without | A thin sheet or cover that came to rest on another part under the load had no pull on its supports and bolts | Unsafe: a lid of 1 mm on a stop had a slip safety factor of 52 that is 2 | 0.4.2 and older | after 0.4.2 |
| Static | The safety factor of a bar that is pressed while it bends, or of a sheet that comes to rest on a stop, came from the stress before it moved | Unsafe: a bar that is pressed with a tenth of its buckling load has 8 % more stress than it said, with half of it up to twice as much. Its bolts carry more by the same share. A strip on a stop had 276 MPa where it said 264. For other sheets that stretch the stress read too high, up to twice | 0.4.2 and older | after 0.4.2 |
| Vibration | The stress of the steady load was that of the part before it moved, and its supports carried no pull of a stretched sheet | Unsafe for a bar that is pressed while it bends: 35 MPa where it has 49 with half of its buckling load. A sheet that stretches read too much stress and no pull | 0.4.2 and older | after 0.4.2 |
| Fatigue | The stress at each end of the load cycle was a share of that of one solve, also for a part that moves so far that its stress does not follow the load | Unsafe for a bar that is pressed while it bends: 17.6 MPa of swing where it has 24.4 with half of its buckling load. The life of a sheet that stretches read too short | 0.4.2 and older | after 0.4.2 |
| Contact without bolts | A thin sheet that heat or cold works on and that comes to rest on another part had no pull on its supports from its stretch, and only a warning | Unsafe in the cold: 689 N on a wall where it is 1084 N at 10 °C below the walls | 0.4.2 and older | after 0.4.2 |
| Contact with friction | A part that friction alone holds and that is pressed while it bends had the movement and stress of a part that is not pressed, with a warning | Unsafe: a post with 0.43 of its buckling load moves 1.7 times as far | 0.4.2 and older | after 0.4.2 |

A solver version stands in every saved result (`result_version`); `core/sim/result_version.h` says when it is raised.
