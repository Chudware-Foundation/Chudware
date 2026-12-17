#pragma once

namespace chudware::sim {

// The engine build id a study records in its provenance. libchudware sets it when it loads
// (api/build_id.cpp); a test or tool that links the simulation code directly reports
// "unknown". Do not include version_info.h in the simulation code instead: the id changes
// with every commit, which would recompile that code and relink every test that uses it.
inline const char* engine_build_id = "unknown";

}  // namespace chudware::sim
