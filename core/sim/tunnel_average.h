// The average of the forces in a wind tunnel run, and when it may start (used by tunnel_run.cpp).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace chudware::sim {

// 97.5% point of Student's t.
inline double student(int dof) {
    static const double t[] = {12.71, 4.30, 3.18, 2.78, 2.57, 2.45, 2.36, 2.31, 2.26, 2.23,
                               2.20, 2.18, 2.16, 2.14, 2.13, 2.12, 2.11, 2.10, 2.09, 2.09};
    return dof < 1 ? t[0] : t[std::min(dof, 20) - 1];
}

// Mean and unsteadiness of the forces, in bins of equal time.
struct TunnelAverage {
    std::vector<std::array<double, 9>> bin;
    std::vector<std::array<double, 3>> swing;  // standard deviation of the force inside each bin
    std::array<double, 9> open{}, total{};
    std::array<double, 3> square{}, open_square{};
    int in_open = 0, samples = 0, per_bin = 1;
    void add(const std::array<double, 9>& v) {
        for (int k = 0; k < 9; ++k) { open[k] += v[k]; total[k] += v[k]; }
        for (int k = 0; k < 3; ++k) { square[k] += v[k] * v[k]; open_square[k] += v[k] * v[k]; }
        ++samples;
        if (++in_open < per_bin) return;
        for (double& o : open) o /= in_open;
        bin.push_back(open);
        std::array<double, 3> s;
        for (int k = 0; k < 3; ++k) s[k] = std::sqrt(std::max(0.0, open_square[k] / in_open - open[k] * open[k]));
        swing.push_back(s);
        open = {};
        open_square = {};
        in_open = 0;
    }
    // Whether neither the mean force nor its swing still changes from one pair of bins to the next. Vortices take
    // many widths to grow to their full strength, and the drag grows with them.
    bool settled() const {
        const size_t n = bin.size();
        if (n < 4) return false;
        const double drag = std::abs(bin[n - 1][0]);
        for (int k = 0; k < 3; ++k) {
            const double mean_before = 0.5 * (bin[n - 4][k] + bin[n - 3][k]), mean_now = 0.5 * (bin[n - 2][k] + bin[n - 1][k]);
            const double before = 0.5 * (swing[n - 4][k] + swing[n - 3][k]), now = 0.5 * (swing[n - 2][k] + swing[n - 1][k]);
            if (std::abs(mean_now - mean_before) > 0.01 * drag) return false;
            if (std::abs(now - before) > 0.1 * std::max(now, before) + 0.001 * drag) return false;
        }
        return true;
    }
    double mean(int k) const { return samples ? total[k] / samples : 0.0; }
    // 95% half width of the mean of component k from the scatter of the bins.
    double error(int k) const {
        const int n = static_cast<int>(bin.size());
        if (n < 3) return 1e30;
        double m = 0.0, s = 0.0;
        for (const auto& b : bin) m += b[k] / n;
        for (const auto& b : bin) s += (b[k] - m) * (b[k] - m);
        return student(n - 1) * std::sqrt(s / (n - 1) / n);
    }
};

}  // namespace chudware::sim
