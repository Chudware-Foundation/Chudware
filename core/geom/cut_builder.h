// cut_builder.h — BRepAlgoAPI_Cut with the same result and history, but quicker for many tools.
//
// The kernel splits the faces of all solids where they meet. It then rebuilds every solid from
// them, the parts of the tools inside the target included, and drops those parts in the end. For
// a plate with hundreds of holes that is a good part of the time. Here each solid of the target is
// put together straight from the faces that stay: its own outside the tools, and those of the
// tools inside it, reversed. The kernel does the rest, and all of it where the faces do not tell
// what stays, as when tools overlap or the faces left do not close up.
#pragma once

#include <BRepAlgoAPI_Cut.hxx>

namespace geom {

class CutOperation : public BRepAlgoAPI_Cut {
public:
    void Build(const Message_ProgressRange& range = Message_ProgressRange()) override;
};

}  // namespace geom
