// core/piping/schema.h — schema validation + factories for aicad.piping/1
// documents. C++ port of engine_oracle/piping/schema.py (the executable form
// of contracts/piping_schema.md): structural validation only — error strings
// carry the same JSON-path-ish locators as the oracle, byte-for-byte.
// Coordinates are [x, y, z] in mm; angles in degrees.
#pragma once

#include <set>
#include <string>
#include <vector>

#include "piping/pyutil.h"

namespace chudware::piping {

using pyutil::ojson;

inline const char* SCHEMA_PIPING = "aicad.piping/1";

// Factories (mirroring the oracle's new_* helpers).
ojson new_piping(const std::string& name = "Piping");
ojson new_pipe_run(const std::string& id, const ojson& path, const ojson& nps,
                   const std::string& schedule = "40", const std::string& name = "Run",
                   const ojson& bore_mm = nullptr);
ojson new_fitting(const std::string& id, const std::string& type, const ojson& nps,
                  const ojson& origin = nullptr, const std::string& schedule = "40",
                  const std::string& name = "Fitting", const ojson& params = nullptr);

bool is_piping(const ojson& doc);
// Next unused "<prefix><n>" id ("r" -> runs, "ft" -> fittings).
std::string next_id(const ojson& doc, const std::string& prefix);

// Validators — each returns a list of error strings (empty = valid).
std::vector<std::string> validate_k_model(const ojson& model,
                                         const std::string& loc = "k_model");
// Accepted `params` keys for a fitting type (piping_edit refuses any other key by name).
std::set<std::string> fitting_param_keys(const std::string& type);
std::vector<std::string> validate_run(const ojson& run, const std::string& loc = "run");
std::vector<std::string> validate_fitting(const ojson& ft,
                                          const std::string& loc = "fitting");
std::vector<std::string> validate_piping(const ojson& doc);
// Flow deflection (degrees) at `at`: a path vertex of an active run, or the joint of exactly
// two active run ends. -1 where neither is within `tol`.
double turn_angle_deg(const ojson& doc, const ojson& at, double tol);
// False for a suppressed fitting and for one whose pipe is suppressed: its owner run, or
// either leg of an elbow that joins two runs.
bool fitting_active(const ojson& doc, const ojson& ft, double tol);
// Joints where the pipe size changes with no reducer to change it.
std::vector<std::string> joint_warnings(const ojson& doc, double tol);

inline std::vector<std::string> validate(const ojson& doc) { return validate_piping(doc); }

}  // namespace chudware::piping
