// The stiffness and the mass of a mesh, put together in place. A list of every entry of every element, from which a sparse
// matrix can also be made, takes several times the memory of the matrices themselves.
#pragma once

#include <cstddef>
#include <vector>

#include <Eigen/SparseCore>

namespace chudware::sim {

class MeshMatrix {
public:
    // `reduced` gives the row of each free 3 * node + axis, in rising order, and -1 for one that is held.
    MeshMatrix(const std::vector<int>& elements, int nodes_per_elem, const std::vector<int>& reduced, int n_free);

    // Zero matrices with room for all that the elements add. False when there are more entries than an index can count.
    bool every_axis(Eigen::SparseMatrix<double>& A) const { return room(A, false); }
    bool same_axis(Eigen::SparseMatrix<double>& A) const { return room(A, true); }  // each axis with itself only

    // Adds the matrix of an element, column by column: `of_element(3 * a + i, 3 * b + j)`.
    template <class Element>
    void add_every_axis(Eigen::SparseMatrix<double>& A, const int* nodes, const Element& of_element) const {
        for (int b = 0; b < per_element_; ++b)
            for (int a = 0; a < per_element_; ++a) {
                // The columns of a node hold the same rows, and the free axes of a node follow each other.
                std::ptrdiff_t place = -1;
                for (int j = 0; j < 3; ++j) {
                    const int column = reduced_[static_cast<std::size_t>(3 * nodes[b] + j)];
                    if (column < 0) continue;
                    double* const first = A.valuePtr() + A.outerIndexPtr()[column];
                    std::ptrdiff_t next = place;
                    for (int i = 0; i < 3; ++i) {
                        const int row = reduced_[static_cast<std::size_t>(3 * nodes[a] + i)];
                        if (row < 0) continue;
                        if (place < 0) place = next = &at(A, row, column) - first;
                        first[next++] += of_element(3 * a + i, 3 * b + j);
                    }
                }
            }
    }

    // The same with one number for each pair of nodes, which counts for every axis alike.
    template <class Element>
    void add_same_axis(Eigen::SparseMatrix<double>& A, const int* nodes, const Element& of_nodes) const {
        for (int b = 0; b < per_element_; ++b)
            for (int j = 0; j < 3; ++j) {
                const int column = reduced_[static_cast<std::size_t>(3 * nodes[b] + j)];
                if (column < 0) continue;
                for (int a = 0; a < per_element_; ++a)
                    if (const int row = reduced_[static_cast<std::size_t>(3 * nodes[a] + j)]; row >= 0) at(A, row, column) += of_nodes(a, b);
            }
    }

private:
    bool room(Eigen::SparseMatrix<double>& A, bool alone) const;
    static double& at(Eigen::SparseMatrix<double>& A, int row, int column);

    const std::vector<int>& reduced_;
    int per_element_, free_;
    std::vector<int> start_, beside_;  // the nodes that share an element with each node, itself included, in rising order
};

}  // namespace chudware::sim
