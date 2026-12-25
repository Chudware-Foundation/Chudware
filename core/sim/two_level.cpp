#include "sim/two_level.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <Eigen/Dense>

namespace chudware::sim {
namespace {

constexpr int kMid[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
// The smoother takes the upper part of the spectrum, from this fraction of the largest eigenvalue.
// 1, 2, 3 and 4 steps took 50, 37, 33 and 32 conjugate-gradient steps on a box tube of 48,000
// elements. Two cost least time: more hardly save steps, one costs more solves on the corners.
constexpr double kSmoothFrom = 0.1;
constexpr int kSmoothSteps = 2;

}  // namespace

void symmetric_multiply(const Eigen::SparseMatrix<double>& A, const Eigen::VectorXd& x, Eigen::VectorXd& y,
                        int threads) {
    const int n = static_cast<int>(A.cols());
    const int* start = A.outerIndexPtr();
    const int* row = A.innerIndexPtr();
    const double* value = A.valuePtr();
    y.resize(n);
    const double* from = x.data();
    double* to = y.data();
    (void)threads;
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
    for (int j = 0; j < n; ++j) {  // column j is row j
        double sum = 0.0;
        for (int k = start[j]; k < start[j + 1]; ++k) sum += value[k] * from[row[k]];
        to[j] = sum;
    }
}

std::vector<TwoLevel::Ends> TwoLevel::node_ends(const std::vector<int>& tets, std::size_t nodes) {
    std::vector<Ends> ends(nodes, Ends{-1, -1});
    for (std::size_t e = 0; e < tets.size() / 10; ++e) {
        const int* t = &tets[e * 10];
        for (int m = 0; m < 6; ++m) ends[static_cast<std::size_t>(t[4 + m])] = {t[kMid[m][0]], t[kMid[m][1]]};
        for (int c = 0; c < 4; ++c) ends[static_cast<std::size_t>(t[c])] = {t[c], -1};
    }
    return ends;
}

TwoLevel::TwoLevel(const std::vector<int>& tets, const std::vector<int>& reduced, int rows)
    : parents_(static_cast<std::size_t>(rows)) {
    const std::size_t nodes = reduced.size() / 3;
    const std::vector<Ends> ends = node_ends(tets, nodes);
    std::vector<int> coarse(reduced.size(), -1);
    int n = 0;
    for (std::size_t node = 0; node < nodes; ++node)
        for (std::size_t axis = 0; axis < 3; ++axis)
            if (ends[node][0] == static_cast<int>(node) && reduced[3 * node + axis] >= 0)
                coarse[3 * node + axis] = n++;
    std::vector<std::pair<int, int>> first;  // first row of each node, and how many it has
    for (std::size_t node = 0; node < nodes; ++node) {
        int low = -1, count = 0;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const int row = reduced[3 * node + axis];
            if (row < 0) continue;
            low = count++ == 0 ? row : low;
            for (std::size_t end = 0; end < 2; ++end)
                if (ends[node][end] >= 0)
                    parents_[static_cast<std::size_t>(row)][end] = {
                        coarse[3 * static_cast<std::size_t>(ends[node][end]) + axis], ends[node][1] < 0 ? 1.0 : 0.5};
        }
        if (count > 0) first.push_back({low, count});
    }
    std::sort(first.begin(), first.end());
    for (const auto& [row, count] : first) block_start_.push_back(row);
    block_start_.push_back(rows);
    child_start_.assign(static_cast<std::size_t>(n) + 1, 0);
    for (const auto& p : parents_)
        for (const Parent& up : p)
            if (up.row >= 0) ++child_start_[static_cast<std::size_t>(up.row) + 1];
    for (std::size_t i = 1; i < child_start_.size(); ++i) child_start_[i] += child_start_[i - 1];
    child_.resize(static_cast<std::size_t>(child_start_.back()));
    std::vector<int> next(child_start_.begin(), child_start_.end() - 1);
    for (int row = 0; row < rows; ++row)
        for (const Parent& up : parents_[static_cast<std::size_t>(row)])
            if (up.row >= 0) child_[static_cast<std::size_t>(next[static_cast<std::size_t>(up.row)]++)] = row;
}

void TwoLevel::coarse_matrix(const Eigen::SparseMatrix<double>& K, int threads) {
    const int n = static_cast<int>(child_start_.size()) - 1;
    const int* start = K.outerIndexPtr();
    const int* row = K.innerIndexPtr();
    const double* value = K.valuePtr();
    // One range of columns per thread, joined at the end. Every entry is one sum in a fixed order.
    std::vector<std::vector<int>> rows(static_cast<std::size_t>(threads));
    std::vector<std::vector<double>> values(static_cast<std::size_t>(threads));
    std::vector<int> count(static_cast<std::size_t>(n), 0);
#pragma omp parallel for schedule(static, 1) num_threads(threads) if (threads > 1)
    for (int part = 0; part < threads; ++part) {
        auto& r = rows[static_cast<std::size_t>(part)];
        auto& v = values[static_cast<std::size_t>(part)];
        std::vector<double> sum(static_cast<std::size_t>(n), 0.0);
        std::vector<int> seen(static_cast<std::size_t>(n), -1), touched;
        const int from = static_cast<int>(static_cast<long long>(n) * part / threads);
        const int to = static_cast<int>(static_cast<long long>(n) * (part + 1) / threads);
        for (int column = from; column < to; ++column) {
            touched.clear();
            for (int c = child_start_[static_cast<std::size_t>(column)]; c < child_start_[static_cast<std::size_t>(column) + 1]; ++c) {
                const int j = child_[static_cast<std::size_t>(c)];
                double weight = 0.0;
                for (const Parent& up : parents_[static_cast<std::size_t>(j)])
                    if (up.row == column) weight += up.weight;
                for (int k = start[j]; k < start[j + 1]; ++k)
                    for (const Parent& up : parents_[static_cast<std::size_t>(row[k])]) {
                        if (up.row < column) continue;  // also where there is none
                        const auto at = static_cast<std::size_t>(up.row);
                        if (seen[at] != column) {
                            seen[at] = column;
                            sum[at] = 0.0;
                            touched.push_back(up.row);
                        }
                        sum[at] += weight * up.weight * value[k];
                    }
            }
            std::sort(touched.begin(), touched.end());
            count[static_cast<std::size_t>(column)] = static_cast<int>(touched.size());
            for (const int i : touched) {
                r.push_back(i);
                v.push_back(sum[static_cast<std::size_t>(i)]);
            }
        }
    }
    std::size_t entries = 0;
    for (const auto& r : rows) entries += r.size();
    coarse_.resize(n, n);
    coarse_.resizeNonZeros(static_cast<Eigen::Index>(entries));
    int* outer = coarse_.outerIndexPtr();
    outer[0] = 0;
    for (int j = 0; j < n; ++j) outer[j + 1] = outer[j] + count[static_cast<std::size_t>(j)];
    std::size_t at = 0;
    for (std::size_t part = 0; part < rows.size(); ++part) {
        std::copy(rows[part].begin(), rows[part].end(), coarse_.innerIndexPtr() + at);
        std::copy(values[part].begin(), values[part].end(), coarse_.valuePtr() + at);
        at += rows[part].size();
    }
}

bool TwoLevel::update(const Eigen::SparseMatrix<double>& K, int threads,
                      const std::function<bool(std::uint64_t)>& admit) {
    threads_ = std::max(1, threads);
    coarse_matrix(K, threads_);
    if (coarse_.cols() == 0) return false;
    if (!analyzed_) {
        if (!factor_.analyze(coarse_)) return false;
        if (!admit((factor_.factor_entries() + factor_.update_entries_peak()) * sizeof(double))) return false;
        analyzed_ = true;
    }
    if (!factor_.factorize(coarse_, threads_)) return false;

    const int blocks = static_cast<int>(block_start_.size()) - 1;
    block_.resize(static_cast<std::size_t>(blocks));
    for (int b = 0; b < blocks; ++b) {
        const int from = block_start_[static_cast<std::size_t>(b)];
        const int size = block_start_[static_cast<std::size_t>(b) + 1] - from;
        Eigen::Matrix3d m = Eigen::Matrix3d::Identity();
        for (int j = 0; j < size; ++j)
            for (Eigen::SparseMatrix<double>::InnerIterator it(K, from + j); it; ++it)
                if (it.row() >= from && it.row() < from + size) m(it.row() - from, j) = it.value();
        const Eigen::Matrix3d inverse = m.inverse();
        if (!inverse.allFinite()) return false;
        Eigen::Map<Eigen::Matrix3d>(block_[static_cast<std::size_t>(b)].data()) = inverse;
    }
    // Largest eigenvalue of block^-1 K by power iteration, from a fixed start.
    Eigen::VectorXd v(K.cols());
    std::uint32_t state = 1;
    for (Eigen::Index i = 0; i < v.size(); ++i) {
        state = state * 1664525u + 1013904223u;
        v[i] = 0.5 + static_cast<double>(state >> 8) / 16777216.0;
    }
    for (int i = 0; i < 20; ++i) {
        v /= v.norm();
        symmetric_multiply(K, v, product_, threads_);
        block_inverse(product_, v);
        largest_ = v.norm();
    }
    largest_ *= 1.1;
    return std::isfinite(largest_) && largest_ > 0.0;
}

void TwoLevel::block_inverse(const Eigen::VectorXd& r, Eigen::VectorXd& z) const {
    z.resize(r.size());
    const int blocks = static_cast<int>(block_.size());
#pragma omp parallel for schedule(static) num_threads(threads_) if (threads_ > 1)
    for (int b = 0; b < blocks; ++b) {
        const int from = block_start_[static_cast<std::size_t>(b)];
        const int size = block_start_[static_cast<std::size_t>(b) + 1] - from;
        const double* m = block_[static_cast<std::size_t>(b)].data();
        for (int i = 0; i < size; ++i) {
            double sum = 0.0;
            for (int j = 0; j < size; ++j) sum += m[3 * j + i] * r[from + j];
            z[from + i] = sum;
        }
    }
}

// Chebyshev steps from zero on K z = r, over the upper part of the spectrum.
void TwoLevel::smooth(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& r, Eigen::VectorXd& z) {
    const double middle = 0.5 * (1.0 + kSmoothFrom) * largest_, half = 0.5 * (1.0 - kSmoothFrom) * largest_;
    const double sigma = middle / half;
    double rho = 1.0 / sigma;
    block_inverse(r, step_);
    step_ /= middle;
    z = step_;
    rest_ = r;
    for (int i = 1; i < kSmoothSteps; ++i) {
        symmetric_multiply(K, step_, product_, threads_);
        rest_ -= product_;
        const double next = 1.0 / (2.0 * sigma - rho);
        block_inverse(rest_, scaled_);
        step_ = next * rho * step_ + 2.0 * next / half * scaled_;
        rho = next;
        z += step_;
    }
}

void TwoLevel::apply(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& r, Eigen::VectorXd& z) {
    smooth(K, r, z);
    symmetric_multiply(K, z, product_, threads_);
    correction_ = r - product_;
    below_.setZero(coarse_.cols());
    for (Eigen::Index i = 0; i < r.size(); ++i)
        for (const Parent& up : parents_[static_cast<std::size_t>(i)])
            if (up.row >= 0) below_[up.row] += up.weight * correction_[i];
    factor_.solve_in_place(below_.data());
    for (Eigen::Index i = 0; i < r.size(); ++i)
        for (const Parent& up : parents_[static_cast<std::size_t>(i)])
            if (up.row >= 0) z[i] += up.weight * below_[up.row];
    symmetric_multiply(K, z, product_, threads_);
    correction_ = r - product_;
    Eigen::VectorXd more;
    smooth(K, correction_, more);
    z += more;
}

}  // namespace chudware::sim
