// Controlled-impedance + propagation-delay calculators: closed-form transmission-line
// models (Hammerstad-Jensen microstrip, Wheeler stripline, conformal grounded CPW,
// Kirschning-Jansen and Cohn edge-coupled pairs) plus the stackup-driven
// track_impedance() board helper. services/ecad/impedance.py gives each model's source
// and its measured error against the 2-D field solver.
#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace chudware::ecad {

// All geometry in mm; er dimensionless. A stripline's h is the spacing between its planes. Non-finite/non-physical inputs throw OpError.
nlohmann::json microstrip_z0(double w, double h, double t, double er);
nlohmann::json stripline_z0(double w, double h, double t, double er);
nlohmann::json coplanar_z0(double w, double s, double h, double t, double er);

// Edge-coupled differential pair. kind: "microstrip" (default) | "stripline".
// Returns {z0_se, z0_diff, z0_odd, eeff, delay_ps_per_mm, kind, model}.
nlohmann::json diff_pair_z0(double w, double s, double h, double t, double er,
                            const std::string& kind = "microstrip");

// track_impedance(board, track_or_net): track dict, track id string, or net name.
// Returns existing impedance/delay keys plus reference_layers and
// reference_plane_assumption. Throws OpError("invalid_op") for invalid geometry/setup.
nlohmann::json track_impedance(const nlohmann::json& board, const nlohmann::json& track_or_net);

}  // namespace chudware::ecad
