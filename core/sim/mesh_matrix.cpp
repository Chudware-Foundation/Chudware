#include "sim/mesh_matrix.h"

#include <algorithm>
#include <cstdint>

namespace chudware::sim {

MeshMatrix::MeshMatrix(const std::vector<int>& elements, int nodes_per_elem, const std::vector<int>& reduced, int n_free)
    : reduced_(reduced), per_element_(nodes_per_elem), free_(n_free) {
    const std::size_t nodes = reduced.size() / 3, per = static_cast<std::size_t>(nodes_per_elem);
    std::vector<int> first(nodes + 1, 0);  // the elements at each node
    for (const int n : elements) ++first[static_cast<std::size_t>(n) + 1];
    for (std::size_t n = 0; n < nodes; ++n) first[n + 1] += first[n];
    std::vector<int> touching(elements.size()), next(first.begin(), first.end() - 1);
    for (std::size_t i = 0; i < elements.size(); ++i)
        touching[static_cast<std::size_t>(next[static_cast<std::size_t>(elements[i])]++)] = static_cast<int>(i / per);
    start_.assign(nodes + 1, 0);
    std::vector<int> around;
    for (std::size_t n = 0; n < nodes; ++n) {
        around.clear();
        for (int t = first[n]; t < first[n + 1]; ++t) {
            const auto from = elements.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(touching[static_cast<std::size_t>(t)]) * per);
            around.insert(around.end(), from, from + nodes_per_elem);
        }
        std::sort(around.begin(), around.end());
        around.erase(std::unique(around.begin(), around.end()), around.end());
        beside_.insert(beside_.end(), around.begin(), around.end());
        start_[n + 1] = static_cast<int>(beside_.size());
    }
}

bool MeshMatrix::room(Eigen::SparseMatrix<double>& A, bool alone) const {
    A.resize(free_, free_);
    // Once to count and once to fill in the rows, which rise because the free axes are numbered in the order of the nodes.
    const auto each = [&](const auto& column, const auto& entry) {
        for (std::size_t n = 0; n + 1 < start_.size(); ++n)
            for (std::size_t j = 0; j < 3; ++j) {
                const int c = reduced_[3 * n + j];
                if (c < 0) continue;
                for (int k = start_[n]; k < start_[n + 1]; ++k)
                    for (std::size_t i = alone ? j : 0; i < (alone ? j + 1 : 3); ++i)
                        if (const int row = reduced_[3 * static_cast<std::size_t>(beside_[static_cast<std::size_t>(k)]) + i]; row >= 0) entry(row);
                column(c);
            }
    };
    std::int64_t count = 0;
    std::vector<std::int64_t> ends(static_cast<std::size_t>(free_));
    each([&](int c) { ends[static_cast<std::size_t>(c)] = count; }, [&](int) { ++count; });
    if (count > 2000000000) return false;
    A.resizeNonZeros(static_cast<Eigen::Index>(count));
    A.outerIndexPtr()[0] = 0;
    for (int c = 0; c < free_; ++c) A.outerIndexPtr()[c + 1] = static_cast<int>(ends[static_cast<std::size_t>(c)]);
    int* row_of = A.innerIndexPtr();
    each([](int) {}, [&](int row) { *row_of++ = row; });
    std::fill_n(A.valuePtr(), count, 0.0);
    return true;
}

double& MeshMatrix::at(Eigen::SparseMatrix<double>& A, int row, int column) {
    const int* rows = A.innerIndexPtr();
    const int from = A.outerIndexPtr()[column], to = A.outerIndexPtr()[column + 1];
    return A.valuePtr()[std::lower_bound(rows + from, rows + to, row) - rows];
}

}  // namespace chudware::sim
