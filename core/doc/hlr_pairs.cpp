// See hlr_pairs.h.

#include "doc/hlr_pairs.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <new>

#include <HLRAlgo.hxx>
#include <HLRAlgo_EdgesBlock.hxx>
#include <HLRAlgo_Projector.hxx>
#include <HLRAlgo_WiresBlock.hxx>
#include <HLRBRep_EdgeData.hxx>
#include <HLRBRep_FaceData.hxx>
#include <HLRBRep_ShapeBounds.hxx>
#include <HLRBRep_ShapeToHLR.hxx>
#include <HLRTopoBRep_OutLiner.hxx>
#include <Standard_ErrorHandler.hxx>
#include <Standard_Failure.hxx>
#include <Standard_Version.hxx>
#include <TColStd_Array1OfInteger.hxx>

// The layouts below are those of this kernel. Any other one keeps its own table.
#if OCC_VERSION_HEX == 0x070903 && !(defined(_MSC_VER) && defined(_DEBUG))
#define CHUDWARE_OWN_EDGE_PAIRS 1
#endif

namespace chudware::doc {

// TableauRejection of HLRBRep_Data.cxx, unchanged since long before 7.9. Edges count from 0 here.
struct EdgePairs::Table {
    double** params;  // where edge i crosses the edges in others[i], if it crosses them once
    int** others;     // ends with -1
    int* room;        // of others[i]
    int n;
    unsigned long** bits;  // bit j % 32 of bits[i][j / 32], i <= j: the edges do not meet
    int bits_n;
};

namespace {

constexpr int kRoom = 8;  // SIZEUV

#ifdef CHUDWARE_OWN_EDGE_PAIRS
// A private member of a kernel class may be named in an explicit instantiation.
template <class Tag, typename Tag::type Member>
struct Reach {
    friend typename Tag::type member(Tag) { return Member; }
};
struct AlgoData {
    using type = Handle(HLRBRep_Data) HLRBRep_InternalAlgo::*;
    friend type member(AlgoData);
};
struct EdgeCount {
    using type = Standard_Integer HLRBRep_Data::*;
    friend type member(EdgeCount);
};
struct EdgeOrder {
    using type = TColStd_Array1OfInteger HLRBRep_Data::*;
    friend type member(EdgeOrder);
};
struct PairTable {
    using type = TableauRejection* HLRBRep_Data::*;
    friend type member(PairTable);
};
template struct Reach<AlgoData, &HLRBRep_InternalAlgo::myDS>;
template struct Reach<EdgeCount, &HLRBRep_Data::myNbEdges>;
template struct Reach<EdgeOrder, &HLRBRep_Data::myEdgeIndices>;
template struct Reach<PairTable, &HLRBRep_Data::myReject>;
#endif

template <class T>
T* allocate(std::size_t count) {
    void* out = std::calloc(std::max<std::size_t>(count, 1), sizeof(T));
    if (!out) throw std::bad_alloc();
    return static_cast<T*>(out);
}

std::uint64_t key_of(int a, int b) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << 32) |
           static_cast<std::uint32_t>(b);
}

// Edge e of the kernel is row and bit e - 1. The words that hold the edges of a body:
int first_word(const std::pair<int, int>& edges) { return (edges.first - 1) / 32; }
int words_of(const std::pair<int, int>& edges) {
    return (edges.second - 1) / 32 - first_word(edges) + 1;
}

}  // namespace

std::unique_ptr<EdgePairs> EdgePairs::update(HLRBRep_Algo& algo) {
#ifdef CHUDWARE_OWN_EDGE_PAIRS
    const int n = algo.NbShapes();
    // The data of a single shape is made in Load(), with its table.
    if (n > 1) {
        // The rest is HLRBRep_InternalAlgo::Update(), which makes its table with the data.
        std::vector<Handle(HLRBRep_Data)> own(static_cast<std::size_t>(n));
        BRepTopAdaptor_MapOfShapeTool tools;
        std::vector<HLRBRep_ShapeBounds*> shape(own.size());
        int nv = 0, ne = 0, nf = 0;
        for (int i = 0; i < n; ++i) {
            HLRBRep_ShapeBounds& sb = algo.ShapeBounds(i + 1);
            shape[i] = &sb;
            int dv = 0, de = 0, df = 0;
            try {
                OCC_CATCH_SIGNALS
                own[i] = HLRBRep_ShapeToHLR::Load(sb.Shape(), algo.Projector(), tools, sb.NbOfIso());
                dv = own[i]->NbVertices();
                de = own[i]->NbEdges();
                df = own[i]->NbFaces();
            } catch (const Standard_Failure&) {
                own[i] = new HLRBRep_Data(0, 0, 0);
                dv = de = df = 0;
            }
            sb = HLRBRep_ShapeBounds(sb.Shape(), sb.ShapeData(), sb.NbOfIso(), 1, dv, 1, de, 1, df);
            nv += dv;
            ne += de;
            nf += df;
        }
        Handle(HLRBRep_Data) data = new HLRBRep_Data(nv, 1, nf);
        // The table it has now is for one edge. Anything unexpected in it means another kernel.
        Table& table = *reinterpret_cast<Table*>((*data).*member(PairTable{}));
        const bool known = table.n == 1 && table.bits_n == 1 && table.room[0] == kRoom &&
                           std::all_of(table.others[0], table.others[0] + kRoom,
                                       [](int e) { return e == -1; }) &&
                           table.bits[0][0] == 0;
        std::unique_ptr<EdgePairs> pairs;
        if (known) {
            (*data).*member(EdgeCount{}) = ne;
            data->EDataArray().Resize(0, ne, Standard_False);
            ((*data).*member(EdgeOrder{})).Resize(0, ne, Standard_False);
            pairs.reset(new EdgePairs(data, table));
            pairs->start(ne);
        } else {
            data = new HLRBRep_Data(nv, ne, nf);
        }
        nv = ne = nf = 0;
        for (int i = 0; i < n; ++i) {
            int dv, de, df;
            shape[i]->Sizes(dv, de, df);
            shape[i]->Translate(nv, ne, nf);
            data->Write(own[i], nv, ne, nf);
            own[i].Nullify();
            nv += dv;
            ne += de;
            nf += df;
        }
        data->Update(algo.Projector());
        for (HLRBRep_ShapeBounds* sb : shape) {
            int v1, v2, e1, e2, f1, f2;
            sb->Bounds(v1, v2, e1, e2, f1, f2);
            HLRAlgo_EdgesBlock::MinMaxIndices low, high, all_low, all_high, all;
            for (int e = e1; e <= e2; ++e) {
                HLRAlgo::DecodeMinMax(data->EDataArray().ChangeValue(e).MinMax(), low, high);
                if (e == e1) HLRAlgo::CopyMinMax(low, high, all_low, all_high);
                else HLRAlgo::AddMinMax(low, high, all_low, all_high);
            }
            for (int f = f1; f <= f2; ++f) {
                HLRAlgo::DecodeMinMax(data->FDataArray().ChangeValue(f).Wires()->MinMax(), low, high);
                HLRAlgo::AddMinMax(low, high, all_low, all_high);
            }
            HLRAlgo::EncodeMinMax(all_low, all_high, all);
            sb->UpdateMinMax(all);
        }
        static_cast<HLRBRep_InternalAlgo&>(algo).*member(AlgoData{}) = data;
        return pairs;
    }
#endif
    algo.Update();
    return nullptr;
}

EdgePairs::EdgePairs(Handle(HLRBRep_Data) data, Table& table)
    : data_(std::move(data)), table_(table), original_(new Table(table)) {
    table_ = Table{nullptr, nullptr, nullptr, 0, nullptr, 0};
}

void EdgePairs::start(int edges) {
    // The kernel frees and replaces a list that grows, so they all come from malloc.
    rows_.assign(static_cast<std::size_t>(edges), nullptr);
    table_.params = allocate<double*>(rows_.size());
    table_.others = allocate<int*>(rows_.size());
    table_.room = allocate<int>(rows_.size());
    table_.n = table_.bits_n = edges;
    table_.bits = rows_.data();
    for (std::size_t e = 0; e < rows_.size(); ++e) {
        table_.params[e] = allocate<double>(kRoom);
        table_.others[e] = allocate<int>(kRoom);
        table_.room[e] = kRoom;
        std::fill_n(table_.others[e], kRoom, -1);
    }
}

EdgePairs::~EdgePairs() {
    for (int e = 0; e < table_.n; ++e) {
        if (table_.params) std::free(table_.params[e]);
        if (table_.others) std::free(table_.others[e]);
    }
    std::free(table_.params);
    std::free(table_.others);
    std::free(table_.room);
    table_ = *original_;
}

void EdgePairs::open(Edges hidden, Edges hiding) {
    low_ = std::min(hidden, hiding);
    high_ = std::max(hidden, hiding);
    hiding_ = hiding;
    const auto point = [&](const Edges& body, std::vector<unsigned long>& bits, const Edges& others) {
        const std::ptrdiff_t words = words_of(others);
        for (int e = body.first; e <= body.second; ++e)
            rows_[e - 1] = bits.data() + (e - body.first) * words - first_word(others);
    };
    const auto size = [](const Edges& body, const Edges& others) {
        return static_cast<std::size_t>(body.second - body.first + 1) * words_of(others);
    };
    std::vector<unsigned long>& own = own_[hiding.first];
    own.resize(size(hiding, hiding));
    point(hiding, own, hiding);
    if (hidden == hiding) return;
    pair_.assign(size(low_, high_), 0);
    point(low_, pair_, high_);  // the kernel looks in the row of the lower edge
    const auto kept = kept_.find(key_of(low_.first, high_.first));
    if (kept == kept_.end()) return;
    for (const auto& [at, bits] : kept->second) pair_[at] = bits;
    kept_.erase(kept);
}

void EdgePairs::close(bool again) {
    for (const Edges& body : {low_, high_})
        std::fill(rows_.begin() + (body.first - 1), rows_.begin() + body.second, nullptr);
    if (!again) return;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> set;
    for (std::size_t at = 0; at < pair_.size(); ++at)
        if (pair_[at])
            set.emplace_back(static_cast<std::uint32_t>(at), static_cast<std::uint32_t>(pair_[at]));
    if (!set.empty()) kept_[key_of(low_.first, high_.first)] = {set.begin(), set.end()};
}

void EdgePairs::open_face(HLRBRep_FaceData& face) {
    // The rows of a hiding body that comes first hold its pairs with the other body. Those of its
    // own are needed beside them while the kernel tests the face against itself.
    if (low_ == high_ || hiding_ != low_ || face.Simple()) return;
    const std::ptrdiff_t own = words_of(low_), other = words_of(high_);
    const std::ptrdiff_t gap = first_word(high_) - first_word(low_);
    // Row r starts at r * step. The other body's words lie `gap` further on, which must not be
    // where another row keeps its own.
    face_step_ = own + other;
    while (gap > own && (gap % face_step_ < own || gap % face_step_ + other > face_step_)) ++face_step_;
    if (gap <= own) face_step_ = gap + other;
    const Handle(HLRAlgo_WiresBlock)& wires = face.Wires();
    for (int w = 1; w <= wires->NbWires(); ++w)
        for (int k = 1; k <= wires->Wire(w)->NbEdges(); ++k) face_rows_.push_back(wires->Wire(w)->Edge(k));
    std::sort(face_rows_.begin(), face_rows_.end());
    face_rows_.erase(std::unique(face_rows_.begin(), face_rows_.end()), face_rows_.end());
    face_.assign(face_rows_.size() * face_step_ + gap + other, 0);
    const std::vector<unsigned long>& bits = own_[low_.first];
    for (std::size_t r = 0; r < face_rows_.size(); ++r) {
        const std::ptrdiff_t body_row = face_rows_[r] - low_.first;
        unsigned long* const to = face_.data() + static_cast<std::ptrdiff_t>(r) * face_step_;
        for (std::ptrdiff_t k = 0; k < own; ++k) to[k] |= bits[body_row * own + k];
        for (std::ptrdiff_t k = 0; k < other; ++k) to[gap + k] |= pair_[body_row * other + k];
        rows_[face_rows_[r] - 1] = to - first_word(low_);
    }
}

void EdgePairs::close_face() {
    const std::ptrdiff_t own = words_of(low_), other = words_of(high_);
    const std::ptrdiff_t gap = first_word(high_) - first_word(low_);
    if (face_rows_.empty()) return;
    std::vector<unsigned long>& bits = own_[low_.first];
    for (std::size_t r = 0; r < face_rows_.size(); ++r) {
        const std::ptrdiff_t body_row = face_rows_[r] - low_.first;
        const unsigned long* const from = face_.data() + static_cast<std::ptrdiff_t>(r) * face_step_;
        std::copy_n(from, own, bits.data() + body_row * own);
        std::copy_n(from + gap, other, pair_.data() + body_row * other);
        rows_[face_rows_[r] - 1] = pair_.data() + body_row * other - first_word(high_);
    }
    face_rows_.clear();
}

}  // namespace chudware::doc
