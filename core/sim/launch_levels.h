// Random vibration that a unit of a spacecraft is tested with when its launcher's own levels are not known:
// NASA GSFC-STD-7000 (GEVS), tables 2.4-3 and 2.4-4. Hz and g^2/Hz, straight lines on log-log paper. No GUI types: host.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

namespace chudware::sim {

using SpectrumPoint = std::array<double, 2>;  // Hz, level

struct LaunchLevels {
    const char* key;
    const char* name;
    const char* source;
};
inline constexpr LaunchLevels kLaunchLevels[] = {
    {"gevs_qualification", "NASA GEVS qualification", "NASA GSFC-STD-7000 (GEVS), table 2.4-3, qualification"},
    {"gevs_acceptance", "NASA GEVS acceptance", "NASA GSFC-STD-7000 (GEVS), table 2.4-3, acceptance"},
    {"gevs_workmanship", "NASA GEVS workmanship", "NASA GSFC-STD-7000 (GEVS), table 2.4-4, minimum workmanship"},
};

// The spectrum for a unit of `mass_kg`, empty when `key` is none of them. A heavy unit is tested with less. That is the
// mass of the whole unit on the shaker, not of one part in it.
inline std::vector<SpectrumPoint> launch_levels(const std::string& key, double mass_kg = 0.0) {
    const double mass = std::min(mass_kg, 182.0);
    if (key == "gevs_workmanship") {
        const double less = std::min(1.0, 45.4 / std::max(mass, 1e-9));
        if (0.04 * less <= 0.01001) return {{20.0, 0.01}, {2000.0, 0.01}};
        return {{20.0, 0.01}, {80.0 * less, 0.04 * less}, {500.0 / less, 0.04 * less}, {2000.0, 0.01}};
    }
    const bool acceptance = key == "gevs_acceptance";
    if (!acceptance && key != "gevs_qualification") return {};
    const double less = std::min(1.0, 22.7 / std::max(mass, 1e-9)), share = acceptance ? 0.5 : 1.0;
    const double ends = mass > 59.0 ? 0.01 : 0.026 * share * less, middle = 0.16 * share * less;
    return {{20.0, ends}, {50.0, middle}, {800.0, middle}, {2000.0, ends}};
}

// Root mean square of a spectrum, in g: the area below it.
inline double spectrum_rms(const std::vector<SpectrumPoint>& points) {
    double area = 0.0;
    for (std::size_t i = 1; i < points.size(); ++i) {
        const auto [f0, w0] = points[i - 1];
        const auto [f1, w1] = points[i];
        if (!(f1 > f0)) continue;
        const double slope = std::log(w1 / w0) / std::log(f1 / f0);
        area += std::abs(slope + 1.0) < 1e-9 ? w0 * f0 * std::log(f1 / f0) : (w1 * f1 - w0 * f0) / (slope + 1.0);
    }
    return std::sqrt(area);
}

}  // namespace chudware::sim
