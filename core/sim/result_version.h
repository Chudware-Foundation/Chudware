// Which solver a saved simulation result came from. Every result is saved with this number
// (`result_version`), and the app, the Copilot and the report mark one without it, or with a lower
// one, as "Solved with an earlier version of Chudware".
//
// Raise it, together with RESULT_VERSION in services/sim/result_version.py, when a change moves a
// published number: a stress, a frequency, a temperature, a drag, a safety factor. A fault that is
// corrected also gets a row in docs/simulation/CHANGED_RESULTS.md. One step per release is enough,
// however many changes it has. Leave it alone when numbers stay the same.
// kCacheSchema in sim_cache.cpp is raised more often, for every change to a cached entry; raising
// this number clears that cache as well.
//
// The app's version cannot serve: builds with the old and the new solvers share 0.3.x.
// 1: 0.4.0. Results of 0.3.11 and older carry no number.
// 2: after 0.4.0. A peak on a loose element, or a part that moved farther than its own size, no longer
//    gives a safety factor; 0.4.0 saved one without a warning. Contact no longer settles with
//    overlapping pairs left out, and linear elements give no safety factor in any study. The mesh
//    keeps the corners, straight edges and bore rims of the part; before, a pressurised bore could
//    lose 5 % of its load. The peak stress and safety factor count the stress at fixed faces, which
//    read up to 27 % too low. Rollers and symmetry planes hold beside resting parts too; before, a
//    study with resting parts left them out without a word.
// 3: after 0.4.2. Touching faces share their push as a pressure; the peak stress under a round
//    contact read up to twice too high. Parts with fillets that fade out or with rounded pipe joints
//    keep their edges; before, the mesh of such a part could cut them up. Glued and touching faces pass
//    their load over the pieces that both meshes share; before, the stress at a joint of two unlike
//    meshes could be 50 % off. Fatigue with contact counts the loads at which parts begin or stop
//    touching; before, a life came from the two ends of the cycle alone and could be too long. The bore
//    of a boss that touches the edge of its plate stays open; in some parts it was filled in. The load at
//    which a thin bent part collapses is found on finer elements; before, it could read 8 % too high.
//    Heating over time stores heat in the way that suits quadratic elements; before, a part that cools
//    could show a peak 20 degrees above its start, and one just heated could read 12 % too cold.
//    A material without a yield strength gives no safety factor; before, 250 MPa was put in for it.
//    The stress in a butt weld counts bending through the plate; before, a bent weld read almost nothing.
//    A bolted joint that opens at one bolt fails; before, the clamp left at the other bolts could hide it.
//    The bending of a bolt counts in what it carries; before, only its pull did.
//    With a yield strength of the yielding law, stress and safety factors follow that one; before, they followed the
//    material's own while the metal yielded at the other.
//    A mass on a wide face moves with all of it; before, a frequency could read 1.3 % too high or too low.
//    A wind tunnel run waits for the vortices behind a body; before, the drag of a long bar could read 9 % too low.
//    The stress at a clamp follows the curve of the bending; before, a clamped plate on coarse elements read up to 11 % too low.
//    The forces of the clamp count there too; before, the end of a clamped tube read up to 13 % too low.
//    A bolt near a clamp no longer raises the stress there; before, it could read about 80 % too high.
//    The mesh is finer under the heads and nuts of bolts; before, the stress beside them read about 5 % too low.
//    The elements beside sharp inner corners are finer; before, frequencies and buckling loads of parts with thin walls could
//    read 1.6 % too high, movement 2.5 % and stress away from the corner 10 % too low.
//    A load or support covers all of a large curved face with a hole in it, and stays on its own side of a thin wall; before,
//    a fifth of the face could be left out, and a pressure could act on both sides and all but cancel.
//    The safety factor of a part that moves far counts its real stress; before, it could read 8 % too high for a bar that is pressed
//    while it bends, and near buckling much more. Vibration studies count that stress of their steady load too, and
//    fatigue studies that at each end of the load cycle.
#pragma once

namespace chudware::sim {
inline constexpr int kResultVersion = 3;
}
