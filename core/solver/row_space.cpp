#include "row_space.h"

#include <Eigen/OrderingMethods>

#include <algorithm>
#include <cmath>
#include <random>
#include <utility>

namespace chudware::solver {

std::optional<RowSpace> RowSpace::of(const Eigen::MatrixXd& J, double tol) {
    return of(Eigen::SparseMatrix<double>(J.sparseView()), tol);
}

std::optional<RowSpace> RowSpace::of(const Eigen::SparseMatrix<double>& by_column, double tol) {
    using Row = std::vector<std::pair<int, double>>;  // (column, value) by column
    const int n = static_cast<int>(by_column.cols()), m = static_cast<int>(by_column.rows());
    RowSpace out;
    if (static_cast<double>(by_column.nonZeros()) > 0.1 * m * n) return std::nullopt;
    Eigen::PermutationMatrix<Eigen::Dynamic, Eigen::Dynamic, int> order;
    Eigen::COLAMDOrdering<int>()(by_column, order);
    order = order.inverse().eval();
    std::vector<Row> rows(m);
    double longest = 0.0;
    for (int c = 0; c < n; ++c) {
        const int from = order.indices()(c);
        longest = std::max(longest, by_column.col(from).squaredNorm());
        for (Eigen::SparseMatrix<double>::InnerIterator it(by_column, from); it; ++it)
            rows[it.row()].emplace_back(c, it.value());
    }
    longest = std::sqrt(longest);
    // The margins leave no room for a dense factorization with this tolerance to disagree.
    const double nothing = 1e-13 * longest;
    const double limit = std::max({tol, tol * longest,
        static_cast<double>(std::max(m, n)) * 2.3e-16 * longest});
    if (nothing * std::sqrt(static_cast<double>(n)) > 1e-3 * tol) return std::nullopt;

    // Givens rotations against the factor, column by column. The factor only takes them over
    // when the row turns out to be independent, so it is the factor of those rows alone.
    std::vector<Row> factor(n);  // by pivot column; empty where a column has no pivot
    std::vector<std::pair<int, Row>> changed;
    for (int r = 0; r < m; ++r) {
        Row left = rows[r];
        changed.clear();
        bool independent = false;
        std::size_t start = 0;
        while (start < left.size()) {
            const auto [c, b] = left[start];
            if (std::abs(b) <= nothing) {
                ++start;
                continue;
            }
            const Row& pivot = factor[c];
            if (pivot.empty()) {
                changed.emplace_back(c, Row(left.begin() + start, left.end()));
                independent = true;
                break;
            }
            const double a = pivot.front().second, h = std::hypot(a, b);
            Row up, down;
            up.reserve(pivot.size() + left.size() - start);
            down.reserve(pivot.size() + left.size() - start);
            up.emplace_back(c, h);
            std::size_t i = 1, k = start + 1;
            while (i < pivot.size() || k < left.size()) {
                const int ci = i < pivot.size() ? pivot[i].first : n;
                const int ck = k < left.size() ? left[k].first : n;
                const int col = std::min(ci, ck);
                const double p = ci == col ? pivot[i++].second : 0.0;
                const double q = ck == col ? left[k++].second : 0.0;
                const double u = (a * p + b * q) / h, d = (a * q - b * p) / h;
                if (u != 0.0) up.emplace_back(col, u);
                if (d != 0.0) down.emplace_back(col, d);
            }
            changed.emplace_back(c, std::move(up));
            left = std::move(down);
            start = 0;
        }
        if (!independent) {
            out.dependent_.push_back(r);
            continue;
        }
        for (auto& [c, row] : changed) factor[c] = std::move(row);
        out.independent_.push_back(r);
    }

    std::vector<Eigen::Triplet<double>> entries;
    for (int k = 0; k < out.rank(); ++k)
        for (const auto& [c, value] : rows[out.independent_[k]])
            entries.emplace_back(k, order.indices()(c), value);
    out.rows_.resize(out.rank(), n);
    out.rows_.setFromTriplets(entries.begin(), entries.end());
    if (out.rank() == 0) return out;
    out.gram_ = std::make_unique<Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>>>(
        Eigen::SparseMatrix<double>(out.rows_ * out.rows_.transpose()));
    if (out.gram_->info() != Eigen::Success) return std::nullopt;
    // The smallest singular value of the independent rows, by inverse iteration.
    Eigen::VectorXd x(out.rank());
    for (int k = 0; k < out.rank(); ++k) x(k) = 1.0 + 0.1 * std::sin(12.9898 * (k + 1));
    double largest = 0.0;
    for (int i = 0; i < 12; ++i) {
        x = out.gram_->solve(x.normalized()).eval();
        if (!x.allFinite()) return std::nullopt;
        largest = std::max(largest, x.norm());
    }
    // A pivot of a dense QR is at least this value over the square root of the size.
    const double margin = std::max(100.0, 2.0 * std::sqrt(static_cast<double>(n)));
    if (largest * (margin * limit) * (margin * limit) > 1.0) return std::nullopt;
    return out;
}

Eigen::VectorXd RowSpace::take_out(Eigen::VectorXd& v) const {
    Eigen::VectorXd sum = Eigen::VectorXd::Zero(rank());
    for (int pass = 0; pass < 3 && rank() > 0; ++pass) {  // the later ones remove rounding
        const Eigen::VectorXd part = gram_->solve(rows_ * v);
        sum += part;
        v -= rows_.transpose() * part;
        if (part.norm() <= 1e-15 * sum.norm()) break;
    }
    return sum;
}

std::optional<Eigen::VectorXd> RowSpace::combination(const Eigen::VectorXd& row) const {
    Eigen::VectorXd left = row;
    const Eigen::VectorXd sum = take_out(left);
    if (!(left.norm() <= 1e-10 * std::max(row.norm(), 1.0))) return std::nullopt;
    return sum;
}

Eigen::VectorXd RowSpace::freedom() const {
    const int n = static_cast<int>(rows_.cols());
    Eigen::VectorXd out = Eigen::VectorXd::Zero(n);
    if (rank() == n) return out;
    if (rank() == 0) return Eigen::VectorXd::Ones(n);
    // What the rows leave of a random vector is zero in the variables they determine, and in no
    // others: four in a row below this limit would take a chance of one in 10^12.
    std::mt19937 gen(1);
    std::normal_distribution<double> normal;
    Eigen::VectorXd moves = Eigen::VectorXd::Zero(n);
    for (int k = 0; k < 4; ++k) {
        Eigen::VectorXd v = Eigen::VectorXd::NullaryExpr(n, [&] { return normal(gen); });
        take_out(v);
        moves = moves.cwiseMax(v.cwiseAbs());
    }
    // The square of the length is 1 - a' M^-1 a, with a the variable's column and M = rows_ rows_^T
    // = L D L'. Of L^-1 a only the few entries above those of a in the elimination tree are not zero.
    const Eigen::SparseMatrix<double> columns = rows_;
    const Eigen::SparseMatrix<double> L = gram_->matrixL().nestedExpression();
    const Eigen::VectorXd D = gram_->vectorD();
    const auto& place = gram_->permutationP().indices();
    std::vector<double> value(rank(), 0.0);
    std::vector<char> used(rank(), 0);
    std::vector<int> reached;
    for (int c = 0; c < n; ++c) {
        if (moves(c) < 1e-9) continue;
        reached.clear();
        for (Eigen::SparseMatrix<double>::InnerIterator it(columns, c); it; ++it) {
            int k = place(it.row());
            value[k] = it.value();
            while (!used[k]) {
                used[k] = 1;
                reached.push_back(k);
                if (const Eigen::SparseMatrix<double>::InnerIterator above(L, k); above) k = above.row();
            }
        }
        std::sort(reached.begin(), reached.end());
        double held = 0.0;
        for (const int k : reached) {
            const double y = value[k];
            held += y * y / D(k);
            for (Eigen::SparseMatrix<double>::InnerIterator it(L, k); it; ++it)
                value[it.row()] -= it.value() * y;
            value[k] = 0.0;
            used[k] = 0;
        }
        if (held < 1.0 - 1e-4) {
            out(c) = std::sqrt(1.0 - held);
            continue;
        }
        Eigen::VectorXd unit = Eigen::VectorXd::Unit(n, c);  // too small for a difference
        take_out(unit);
        out(c) = unit.norm();
    }
    return out;
}

}  // namespace chudware::solver
