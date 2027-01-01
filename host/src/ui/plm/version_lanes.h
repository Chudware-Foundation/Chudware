// PLM history graph: which lane each version sits in and which lines cross each row.
//
// Pure layout over ids, newest first, every version before its parents (contract plm.md C.5).
// The main line keeps lane 0 from top to bottom, whichever branch is being worked on, so the
// graph reads the same after a switch. Lines never jump: what leaves the bottom of one row
// enters the top of the next.
#pragma once

#include <string>
#include <vector>

namespace ui::plmlanes {

struct Commit {
    std::string              id;
    std::vector<std::string> parents;
    bool                     quiet = false;   // an unnamed automatic save, may be folded away
};

// A line from lane `from` to lane `to` across one half of a row. `color` is stable for the
// whole length of a branch; 0 is the main line.
struct Line { int from = 0, to = 0, color = 0; };

struct Row {
    std::string       id;
    int               lane = 0, color = 0;
    int               folded = 0;   // automatic saves folded into the line below this row
    std::vector<Line> top;          // row's upper edge -> its middle
    std::vector<Line> bottom;       // row's middle -> its lower edge
};

struct Graph {
    std::vector<Row> rows;
    int              lanes = 0;
};

// `mainTip` is the newest version of the main line ("" = none known). With `foldQuiet`, quiet
// versions in the middle of a straight line are left out and counted on the row above them.
Graph layout(const std::vector<Commit>& commits, const std::string& mainTip, bool foldQuiet);

}  // namespace ui::plmlanes
