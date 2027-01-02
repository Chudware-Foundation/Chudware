// cut_builder.h — BRepAlgoAPI_Cut with the same result and history, but quicker for many tools.
//
// The kernel splits the faces of all solids where they meet. It then rebuilds every solid from
// them, the parts of the tools inside the target included, and drops those parts in the end. For
// a plate with hundreds of holes that is a good part of the time. Here each solid of the target is
// put together straight from the faces that stay: its own outside the tools, and those of the
// tools inside it, reversed. The kernel does the rest, and all of it where the faces do not tell
// what stays, as when tools overlap or the faces left do not close up.
//
// A part with hundreds of separate holes cuts its plate once for every hole, and the kernel looks
// through all earlier ones each time. What it finds out about those is remembered (CutMemory) or
// left out where it cannot change the result.
#pragma once

#include <BRepAlgoAPI_Cut.hxx>

#include <memory>

namespace geom {

// While one lives, the cuts on its thread remember which wires of a face are holes. Holds the
// edges of those wires, so that no others can take their place.
class CutMemory {
public:
    CutMemory();
    ~CutMemory();
    CutMemory(const CutMemory&) = delete;
    CutMemory& operator=(const CutMemory&) = delete;

    // How many wires were classified under the newest one on this thread.
    int classified() const;

    struct Wires;

private:
    std::shared_ptr<Wires> outer_;
};

class CutOperation : public BRepAlgoAPI_Cut {
public:
    void Build(const Message_ProgressRange& range = Message_ProgressRange()) override;
};

}  // namespace geom
