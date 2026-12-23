// Which solver a saved simulation result came from. Every result is saved with this number
// (`result_version`), and the app, the Copilot and the report mark one without it, or with a lower
// one, as "Solved with an earlier version of Chudware".
//
// Raise it, together with RESULT_VERSION in services/sim/result_version.py, when a change moves a
// published number: a stress, a frequency, a temperature, a drag, a safety factor. One step per
// release is enough, however many changes it has. Leave it alone when numbers stay the same.
// kCacheSchema in sim_cache.cpp is raised more often, for every change to a cached entry; raising
// this number clears that cache as well.
//
// The app's version cannot serve: builds with the old and the new solvers share 0.3.x.
// 1: 0.4.0. Results of 0.3.11 and older carry no number.
#pragma once

namespace chudware::sim {
inline constexpr int kResultVersion = 1;
}
