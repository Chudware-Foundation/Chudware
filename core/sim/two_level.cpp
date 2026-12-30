#include "sim/two_level.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <new>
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

// The entries of the factor of the groups, at six unknowns each.
std::uint64_t group_factor_entries(const std::vector<int>& elements, std::size_t nodes_per_elem,
                                   const std::vector<int>& group) {
    std::vector<Eigen::Triplet<double>> pairs;
    int groups = 0;
    for (std::size_t e = 0; e < elements.size(); e += nodes_per_elem)
        for (std::size_t a = 0; a < nodes_per_elem; ++a) {
            const int at = group[static_cast<std::size_t>(elements[e + a])];
            groups = std::max(groups, at + 1);
            for (std::size_t b = 0; b < nodes_per_elem; ++b)
                if (const int other = group[static_cast<std::size_t>(elements[e + b])]; other < at)
                    pairs.emplace_back(at, other, 1.0);
        }
    for (int i = 0; i < groups; ++i) pairs.emplace_back(i, i, 1.0);
    Eigen::SparseMatrix<double> graph(groups, groups);
    graph.setFromTriplets(pairs.begin(), pairs.end());
    SupernodalLLT symbolic;
    if (!symbolic.analyze(graph)) return UINT64_MAX;
    return 36 * static_cast<std::uint64_t>(symbolic.factor_entries() + symbolic.update_entries_peak());
}

// Vectors are taken kMany at a time where there are several, with their entries side by side. Reading a large matrix from
// memory takes most of the time of a product, and it is then read once for all of them.
constexpr int kMany = 8;

template <int C>
void multiply(const Eigen::SparseMatrix<double>& A, const double* from, double* to, int threads) {
    const int n = static_cast<int>(A.cols());
    const int* start = A.outerIndexPtr();
    const int* row = A.innerIndexPtr();
    const double* value = A.valuePtr();
    (void)threads;
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
    for (int j = 0; j < n; ++j) {  // column j is row j
        double sum[C] = {};
        for (int k = start[j]; k < start[j + 1]; ++k) {
            const double* x = from + static_cast<std::ptrdiff_t>(row[k]) * C;
            for (int c = 0; c < C; ++c) sum[c] += value[k] * x[c];
        }
        for (int c = 0; c < C; ++c) to[static_cast<std::ptrdiff_t>(j) * C + c] = sum[c];
    }
}

template <class Each>
void in_parallel(Eigen::Index n, int threads, const Each& each) {
    (void)threads;
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
    for (std::int64_t i = 0; i < static_cast<std::int64_t>(n); ++i) each(i);
}

// Calls `solve(from, to)` for all columns of X, kMany of them at a time.
template <class Solve>
void by_the_many(const Eigen::MatrixXd& X, Eigen::MatrixXd& Y, int threads, const Solve& solve) {
    const Eigen::Index n = X.rows();
    Y.resize(n, X.cols());
    Eigen::VectorXd from(n * kMany), to(n * kMany);
    for (Eigen::Index first = 0; first < X.cols(); first += kMany) {
        const Eigen::Index count = std::min<Eigen::Index>(kMany, X.cols() - first);
        in_parallel(n, threads, [&](Eigen::Index i) {
            for (Eigen::Index c = 0; c < kMany; ++c) from[i * kMany + c] = c < count ? X(i, first + c) : 0.0;
        });
        solve(from, to);
        in_parallel(n, threads, [&](Eigen::Index i) {
            for (Eigen::Index c = 0; c < count; ++c) Y(i, first + c) = to[i * kMany + c];
        });
    }
}

}  // namespace

void symmetric_multiply(const Eigen::SparseMatrix<double>& A, const Eigen::VectorXd& x, Eigen::VectorXd& y,
                        int threads) {
    y.resize(A.cols());
    multiply<1>(A, x.data(), y.data(), threads);
}

void symmetric_multiply(const Eigen::SparseMatrix<double>& A, const Eigen::MatrixXd& X, Eigen::MatrixXd& Y, int threads) {
    by_the_many(X, Y, threads, [&](const Eigen::VectorXd& from, Eigen::VectorXd& to) { multiply<kMany>(A, from.data(), to.data(), threads); });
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

std::vector<int> TwoLevel::node_groups(const std::vector<int>& elements, std::size_t nodes_per_elem,
                                       std::size_t nodes, std::size_t size) {
    std::vector<int> start(nodes + 1, 0);  // the elements at each node
    for (const int n : elements) ++start[static_cast<std::size_t>(n) + 1];
    for (std::size_t n = 0; n < nodes; ++n) start[n + 1] += start[n];
    std::vector<int> touching(elements.size()), next(start.begin(), start.end() - 1);
    for (std::size_t i = 0; i < elements.size(); ++i)
        touching[static_cast<std::size_t>(next[static_cast<std::size_t>(elements[i])]++)] =
            static_cast<int>(i / nodes_per_elem);
    std::vector<int> group(nodes, -1), members;
    int groups = 0;
    for (std::size_t seed = 0; seed < nodes; ++seed) {
        if (group[seed] >= 0 || start[seed] == start[seed + 1]) continue;
        members.assign(1, static_cast<int>(seed));
        group[seed] = groups;
        int beside = -1;  // a finished group
        for (std::size_t m = 0; m < members.size() && members.size() < size; ++m) {
            const auto node = static_cast<std::size_t>(members[m]);
            for (int e = start[node]; e < start[node + 1]; ++e)
                for (std::size_t c = 0; c < nodes_per_elem; ++c) {
                    const int n = elements[static_cast<std::size_t>(touching[static_cast<std::size_t>(e)]) * nodes_per_elem + c];
                    int& of = group[static_cast<std::size_t>(n)];
                    if (of >= 0) {
                        if (of != groups) beside = of;
                    } else {
                        of = groups;
                        members.push_back(n);
                    }
                }
        }
        if (beside >= 0 && members.size() < size / 4)
            for (const int n : members) group[static_cast<std::size_t>(n)] = beside;
        else
            ++groups;
    }
    return group;
}

TwoLevel::TwoLevel(Coarse coarse, const std::vector<double>& points, const std::vector<int>& elements,
                   int nodes_per_elem, const std::vector<int>& reduced, const Eigen::SparseMatrix<double>& K)
    : parents_(static_cast<std::size_t>(K.rows())) {
    const int rows = static_cast<int>(K.rows());
    const int n = coarse == Coarse::Corners
        ? corner_parents(elements, reduced)
        : group_parents(points, elements, static_cast<std::size_t>(nodes_per_elem), reduced,
                        static_cast<std::uint64_t>(K.nonZeros()));
    std::vector<std::pair<int, int>> first;  // first row of each node, and how many it has
    for (std::size_t node = 0; node < reduced.size() / 3; ++node) {
        int low = -1, count = 0;
        for (std::size_t axis = 0; axis < 3; ++axis)
            if (const int row = reduced[3 * node + axis]; row >= 0) low = count++ == 0 ? row : low;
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

// Both return the number of coarse unknowns.
int TwoLevel::corner_parents(const std::vector<int>& tets, const std::vector<int>& reduced) {
    const std::size_t nodes = reduced.size() / 3;
    const std::vector<Ends> ends = node_ends(tets, nodes);
    std::vector<int> coarse(reduced.size(), -1);
    int n = 0;
    for (std::size_t node = 0; node < nodes; ++node)
        for (std::size_t axis = 0; axis < 3; ++axis)
            if (ends[node][0] == static_cast<int>(node) && reduced[3 * node + axis] >= 0)
                coarse[3 * node + axis] = n++;
    for (std::size_t node = 0; node < nodes; ++node)
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const int row = reduced[3 * node + axis];
            if (row < 0) continue;
            for (std::size_t end = 0; end < 2; ++end)
                if (ends[node][end] >= 0)
                    parents_[static_cast<std::size_t>(row)][end] = {
                        coarse[3 * static_cast<std::size_t>(ends[node][end]) + axis], ends[node][1] < 0 ? 1.0 : 0.5};
        }
    return n;
}

int TwoLevel::group_parents(const std::vector<double>& points, const std::vector<int>& elements,
                            std::size_t nodes_per_elem, const std::vector<int>& reduced, std::uint64_t entries) {
    std::vector<int> group;
    for (std::size_t size = 20; size <= 320; size *= 2) {
        group = node_groups(elements, nodes_per_elem, reduced.size() / 3, size);
        if (group_factor_entries(elements, nodes_per_elem, group) <= entries) break;
    }
    std::vector<std::vector<int>> members;
    for (std::size_t node = 0; node < group.size(); ++node) {
        if (group[node] < 0) continue;
        if (static_cast<std::size_t>(group[node]) >= members.size()) members.resize(static_cast<std::size_t>(group[node]) + 1);
        members[static_cast<std::size_t>(group[node])].push_back(static_cast<int>(node));
    }
    using Rigid = Eigen::Matrix<double, 3, 6>;
    int n = 0;
    for (const std::vector<int>& nodes : members) {
        const auto place = [&](int node) { return Eigen::Vector3d(&points[static_cast<std::size_t>(node) * 3]); };
        Eigen::Vector3d middle = Eigen::Vector3d::Zero();
        for (const int node : nodes) middle += place(node) / static_cast<double>(nodes.size());
        double size = 0.0;
        for (const int node : nodes) size = std::max(size, (place(node) - middle).norm());
        const auto rigid = [&](int node) {
            const Eigen::Vector3d r = (place(node) - middle) / (size > 0.0 ? size : 1.0);
            Rigid m;
            m << 1, 0, 0, 0, r.z(), -r.y(), 0, 1, 0, -r.z(), 0, r.x(), 0, 0, 1, r.y(), -r.x(), 0;
            return m;
        };
        // Few free rows may not tell all six motions apart. Such a group only moves along the axes.
        Eigen::Matrix<double, 6, 6> square = Eigen::Matrix<double, 6, 6>::Zero();
        for (const int node : nodes) {
            const Rigid m = rigid(node);
            for (int axis = 0; axis < 3; ++axis)
                if (reduced[static_cast<std::size_t>(node) * 3 + static_cast<std::size_t>(axis)] >= 0)
                    square += m.row(axis).transpose() * m.row(axis);
        }
        const auto lengths = Eigen::SelfAdjointEigenSolver<Eigen::Matrix<double, 6, 6>>(square).eigenvalues();
        const bool turns = lengths(0) > 1e-3 * lengths(5);
        std::array<int, 6> unknown;
        for (int i = 0; i < 6; ++i)
            unknown[static_cast<std::size_t>(i)] = turns || (i < 3 && square(i, i) > 0.0) ? n++ : -1;
        for (const int node : nodes) {
            const Rigid m = rigid(node);
            for (int axis = 0; axis < 3; ++axis) {
                const int row = reduced[static_cast<std::size_t>(node) * 3 + static_cast<std::size_t>(axis)];
                if (row < 0) continue;
                Parents& up = parents_[static_cast<std::size_t>(row)];
                std::size_t at = 0;
                for (int i = 0; i < 6; ++i)
                    if (i == axis || (i >= 3 && i != axis + 3))
                        up[at++] = {unknown[static_cast<std::size_t>(i)], m(axis, i)};
            }
        }
    }
    return n;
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
    gives_way_ = !factor_.factorize(coarse_, threads_);
    if (gives_way_) return false;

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
        block_inverse<1>(product_, v);
        largest_ = v.norm();
    }
    largest_ *= 1.1;
    return std::isfinite(largest_) && largest_ > 0.0;
}

template <int C>
void TwoLevel::block_inverse(const Eigen::VectorXd& r, Eigen::VectorXd& z) const {
    z.resize(r.size());
    in_parallel(static_cast<Eigen::Index>(block_.size()), threads_, [&](Eigen::Index b) {
        const Eigen::Index from = block_start_[static_cast<std::size_t>(b)];
        const Eigen::Index size = block_start_[static_cast<std::size_t>(b) + 1] - from;
        const double* m = block_[static_cast<std::size_t>(b)].data();
        for (Eigen::Index i = 0; i < size; ++i) {
            double sum[C] = {};
            for (Eigen::Index j = 0; j < size; ++j)
                for (int c = 0; c < C; ++c) sum[c] += m[3 * j + i] * r[(from + j) * C + c];
            for (int c = 0; c < C; ++c) z[(from + i) * C + c] = sum[c];
        }
    });
}

// Chebyshev steps from zero on K z = r, over the upper part of the spectrum.
template <int C>
void TwoLevel::smooth(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& r, Eigen::VectorXd& z) {
    const double middle = 0.5 * (1.0 + kSmoothFrom) * largest_, half = 0.5 * (1.0 - kSmoothFrom) * largest_;
    const double sigma = middle / half;
    double rho = 1.0 / sigma;
    block_inverse<C>(r, step_);
    z.resize(r.size());
    rest_.resize(r.size());
    in_parallel(r.size(), threads_, [&](Eigen::Index i) {
        step_[i] /= middle;
        z[i] = step_[i];
        rest_[i] = r[i];
    });
    for (int i = 1; i < kSmoothSteps; ++i) {
        multiply<C>(K, step_.data(), product_.data(), threads_);
        in_parallel(r.size(), threads_, [&](Eigen::Index k) { rest_[k] -= product_[k]; });
        const double next = 1.0 / (2.0 * sigma - rho);
        block_inverse<C>(rest_, scaled_);
        in_parallel(r.size(), threads_, [&](Eigen::Index k) {
            step_[k] = next * rho * step_[k] + 2.0 * next / half * scaled_[k];
            z[k] += step_[k];
        });
        rho = next;
    }
}

template <int C>
void TwoLevel::apply_to(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& r, Eigen::VectorXd& z) {
    const Eigen::Index rows = K.rows(), coarse = coarse_.cols();
    product_.resize(r.size());
    correction_.resize(r.size());
    smooth<C>(K, r, z);
    const auto left = [&] {
        multiply<C>(K, z.data(), product_.data(), threads_);
        in_parallel(r.size(), threads_, [&](Eigen::Index i) { correction_[i] = r[i] - product_[i]; });
    };
    left();
    below_.resize(coarse, C);
    in_parallel(coarse, threads_, [&](Eigen::Index up) {
        double sum[C] = {};
        for (int k = child_start_[static_cast<std::size_t>(up)]; k < child_start_[static_cast<std::size_t>(up) + 1]; ++k) {
            const Eigen::Index row = child_[static_cast<std::size_t>(k)];
            for (const Parent& parent : parents_[static_cast<std::size_t>(row)])
                if (parent.row == up)
                    for (int c = 0; c < C; ++c) sum[c] += parent.weight * correction_[row * C + c];
        }
        for (int c = 0; c < C; ++c) below_(up, c) = sum[c];
    });
    if (C == 1) {
        factor_.solve_in_place(below_.data());
    } else {
        std::array<char, C> solved{};
        in_parallel(C, std::min(threads_, C), [&](Eigen::Index c) {
            try {
                solved[static_cast<std::size_t>(c)] = factor_.solve_in_place(below_.col(c).data());
            } catch (const std::bad_alloc&) {  // must not leave the thread
            }
        });
        if (std::count(solved.begin(), solved.end(), char{0}) > 0) throw std::bad_alloc();
    }
    in_parallel(rows, threads_, [&](Eigen::Index i) {
        for (const Parent& up : parents_[static_cast<std::size_t>(i)])
            if (up.row >= 0)
                for (int c = 0; c < C; ++c) z[i * C + c] += up.weight * below_(up.row, c);
    });
    left();
    smooth<C>(K, correction_, more_);
    in_parallel(r.size(), threads_, [&](Eigen::Index i) { z[i] += more_[i]; });
}

void TwoLevel::apply(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& r, Eigen::VectorXd& z) { apply_to<1>(K, r, z); }

void TwoLevel::apply(const Eigen::SparseMatrix<double>& K, const Eigen::MatrixXd& R, Eigen::MatrixXd& Z) {
    by_the_many(R, Z, threads_, [&](const Eigen::VectorXd& r, Eigen::VectorXd& z) { apply_to<kMany>(K, r, z); });
}

}  // namespace chudware::sim
