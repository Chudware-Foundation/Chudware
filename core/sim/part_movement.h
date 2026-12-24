// How far a linear solve moves the part, against the part's own size. The solve assumes small
// movements. Past the part's own diagonal its stress says nothing about strength; far past it
// the part was not held at all.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::sim {

struct PartMovement {
    // Above this many diagonals the result says that the solve assumes small movements. An end-loaded
    // cantilever that moves 10 % of its length is 1 % off in movement and 0.6 % in stress, at 50 %
    // it is 22 % and 12 % off (exact elastica).
    static constexpr double kLarge = 0.1;
    // Above this many there is no safety factor, verdict or life.
    static constexpr double kNoMargin = 1.0;
    // Above this many the result is refused.
    static constexpr double kNotHeld = 10.0;

    double diagonal_mm = 0.0;
    double largest_mm = 0.0;
    std::array<double, 3> at_mm{};
    double ratio = 0.0;  // 0 when it cannot be measured

    bool large() const { return ratio > kLarge; }
    bool no_margin() const { return ratio > kNoMargin; }
    bool not_held() const { return ratio > kNotHeld; }

    std::string times() const {
        char text[32];
        std::snprintf(text, sizeof text, ratio < 1e5 ? "%.1f" : "%.2g", ratio);
        return text;
    }
    // The refusal of a study that needed the part to be held.
    nlohmann::json refusal(const std::string& study) const {
        char at[96];
        std::snprintf(at, sizeof at, "[%.4g, %.4g, %.4g] mm", at_mm[0], at_mm[1], at_mm[2]);
        return {{"ok", false},
                {"code", "part_not_held"},
                {"error", study + ": The part is not held: it would move " + times() +
                              " times its own size. The largest movement is at " + at +
                              ". Fix the body there, or check that it touches a part that is "
                              "fixed. If it is held, the load is far too large or the units of "
                              "the material are wrong."},
                {"plausibility", evidence()}};
    }
    nlohmann::json evidence() const {
        const bool measured = diagonal_mm > 0.0 && std::isfinite(largest_mm);
        const auto rounded = [](double v) { return std::round(v * 1e6) / 1e6; };
        nlohmann::json out = {
            {"max_disp_over_bbox_diag", measured ? nlohmann::json(rounded(ratio)) : nlohmann::json()},
            {"bbox_diag_mm", measured ? nlohmann::json(rounded(diagonal_mm)) : nlohmann::json()},
            {"flag", not_held() ? "not_held" : no_margin() ? "implausible" : "ok"}};
        if (no_margin()) {
            out["max_disp_mm"] = largest_mm;
            out["max_disp_at_mm"] = at_mm;
        }
        return out;
    }
};

// `points` and `displacement` hold three numbers per node.
inline PartMovement part_movement(const std::vector<double>& points,
                                  const std::vector<double>& displacement) {
    PartMovement out;
    std::array<double, 3> lo{}, hi{};
    bool seeded = false;
    double largest2 = -1.0;
    for (std::size_t i = 0; i + 2 < points.size(); i += 3) {
        const std::array<double, 3> p{points[i], points[i + 1], points[i + 2]};
        if (!std::isfinite(p[0] + p[1] + p[2])) continue;
        for (std::size_t c = 0; c < 3; ++c) {
            lo[c] = seeded ? std::min(lo[c], p[c]) : p[c];
            hi[c] = seeded ? std::max(hi[c], p[c]) : p[c];
        }
        seeded = true;
        if (i + 2 >= displacement.size()) continue;
        const double d2 = displacement[i] * displacement[i] +
                          displacement[i + 1] * displacement[i + 1] +
                          displacement[i + 2] * displacement[i + 2];
        if (d2 > largest2) {
            largest2 = d2;
            out.at_mm = p;
        }
    }
    out.diagonal_mm = std::hypot(hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]);
    out.largest_mm = std::sqrt(std::max(largest2, 0.0));
    if (out.diagonal_mm > 0.0 && std::isfinite(out.largest_mm))
        out.ratio = out.largest_mm / out.diagonal_mm;
    return out;
}

}  // namespace chudware::sim
