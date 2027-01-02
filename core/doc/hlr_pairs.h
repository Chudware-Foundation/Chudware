// The kernel keeps two bits for every pair of edges of a view while it hides lines: 400 MB for the
// 40,000 edges of 600 small parts, and four times that for twice the parts. EdgePairs keeps them
// for the pairs of bodies that can still meet instead. The kernel reads and writes the same bits at
// the same moments, so the lines do not change.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <HLRBRep_Algo.hxx>
#include <HLRBRep_Data.hxx>
#include <HLRBRep_FaceData.hxx>

namespace chudware::doc {

class EdgePairs {
public:
    // Does the work of algo.Update(). Null when it had to be left to algo.Update() itself: for a
    // single shape, or a kernel whose table looks different. The kernel then keeps its own table.
    static std::unique_ptr<EdgePairs> update(HLRBRep_Algo& algo);
    ~EdgePairs();
    EdgePairs(const EdgePairs&) = delete;
    EdgePairs& operator=(const EdgePairs&) = delete;

    using Edges = std::pair<int, int>;  // the first and last edge of a body
    // Before faces of the body `hiding` hide edges of the body `hidden`, which can be the same.
    void open(Edges hidden, Edges hiding);
    // Around each of these faces: the kernel may first compare the edges of the face itself.
    void open_face(HLRBRep_FaceData& face);
    void close_face();
    // `again` when the same two bodies come back the other way round.
    void close(bool again);

private:
    struct Table;
    EdgePairs(Handle(HLRBRep_Data) data, Table& table);
    void start(int edges);

    Handle(HLRBRep_Data) data_;  // the table is part of it
    Table& table_;
    std::unique_ptr<Table> original_;
    std::vector<unsigned long*> rows_;
    std::unordered_map<int, std::vector<unsigned long>> own_;  // pairs within a body, by its first edge
    std::vector<unsigned long> pair_;                          // pairs of the two bodies now open
    // Those that the other way round will need: the words that are not zero, by both first edges.
    std::unordered_map<std::uint64_t, std::vector<std::pair<std::uint32_t, std::uint32_t>>> kept_;
    Edges low_, high_, hiding_;
    std::vector<unsigned long> face_;  // the rows of the face now open, where they need both
    std::vector<int> face_rows_;
    std::ptrdiff_t face_step_ = 0;
};

}  // namespace chudware::doc
