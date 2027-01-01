#pragma once

#include <Bnd_Box.hxx>
#include <TopoDS_Shape.hxx>

#include <memory>

// A solid without the holes, pockets and bosses that lie away from a box. A Boolean of a plate
// with hundreds of holes and one of its screws spends nearly all its time on the other holes.
namespace chudware::geom {

class NearPart {
public:
    explicit NearPart(const TopoDS_Shape& solid);
    ~NearPart();

    // A solid that holds the same material inside `region` as the whole one, and can differ
    // outside it. The whole solid when that would leave out less than half of its faces. Can be
    // called from several threads; the first call looks for what can be left out.
    TopoDS_Shape close_to(const Bnd_Box& region) const;

private:
    struct Data;
    std::unique_ptr<Data> data_;
};

}  // namespace chudware::geom
