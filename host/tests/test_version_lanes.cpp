// PLM history graph: lane assignment, line continuity and folding of automatic saves.
#include "ui/plm/version_lanes.h"

#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace ui::plmlanes;

static void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

static const Row& row(const Graph& g, const std::string& id) {
    for (const auto& r : g.rows) if (r.id == id) return r;
    throw std::runtime_error("no row " + id);
}

// What leaves the bottom of a row is what enters the next, and only in lanes that exist.
static void requireContinuous(const Graph& g) {
    for (size_t i = 0; i < g.rows.size(); ++i) {
        std::set<int> leaves, enters;
        for (const auto& l : g.rows[i].bottom) leaves.insert(l.to);
        if (i + 1 < g.rows.size()) {
            for (const auto& l : g.rows[i + 1].top) enters.insert(l.from);
            require(leaves == enters, "a line breaks between two rows");
        }
        require(g.rows[i].lane < g.lanes, "a row sits outside the graph");
        for (const auto& l : g.rows[i].bottom) require(l.to < g.lanes, "a line leaves the graph");
    }
}

int main() {
    try {
        {   // a straight line
            const Graph g = layout({{"c", {"b"}}, {"b", {"a"}}, {"a", {}}}, "c", false);
            requireContinuous(g);
            require(g.lanes == 1 && g.rows.size() == 3, "one line needs one lane");
            require(g.rows[0].top.empty(), "nothing leads into the newest version");
            require(g.rows[2].bottom.empty(), "nothing leads out of the first version");
        }
        {   // a branch, merged back: m has parents main2 and side1
            const Graph g = layout({{"m", {"main2", "side1"}}, {"side1", {"a"}},
                                    {"main2", {"a"}}, {"a", {}}}, "m", false);
            requireContinuous(g);
            require(row(g, "m").lane == 0 && row(g, "main2").lane == 0 && row(g, "a").lane == 0,
                    "the main line stays in lane 0");
            require(row(g, "side1").lane == 1, "the branch gets its own lane");
            require(row(g, "side1").color != 0, "and its own color");
            require(row(g, "a").top.size() == 2, "both lines end where the branch began");
        }
        {   // working on a branch that is ahead: main still owns lane 0
            const Graph g = layout({{"s2", {"s1"}}, {"s1", {"a"}}, {"a", {"z"}}, {"z", {}}},
                                   "a", false);
            requireContinuous(g);
            require(row(g, "s2").lane == 1 && row(g, "a").lane == 0, "main keeps lane 0");
            require(row(g, "s2").color == row(g, "s1").color, "a branch has one color");
        }
        {   // a free lane is used again, by another color
            const Graph g = layout({{"x", {"b"}}, {"b", {"a"}}, {"y", {"a"}}, {"a", {}}}, "b", false);
            requireContinuous(g);
            require(row(g, "x").lane == 1 && row(g, "y").lane == 1, "lanes are reused");
            require(row(g, "x").color != row(g, "y").color, "colors are not");
        }
        {   // a new branch leaves the color of the older ones alone
            const std::vector<Commit> before{{"y", {"b"}}, {"b", {"a"}}, {"x", {"a"}}, {"a", {}}};
            std::vector<Commit> after = before;
            after.insert(after.begin(), {"new", {"b"}});
            const Graph g = layout(before, "b", false), h = layout(after, "b", false);
            requireContinuous(h);
            require(row(g, "x").color == row(h, "x").color && row(g, "y").color == row(h, "y").color,
                    "colors stay put");
            require(row(h, "new").color == 3, "and the new branch takes the next one");
        }
        {   // history cut off below: the line runs on, nothing crashes
            const Graph g = layout({{"b", {"a"}}}, "b", false);
            require(g.rows[0].bottom.size() == 1, "the cut line is still drawn");
        }
        {   // automatic saves fold, except where a branch starts or history is cut
            const std::vector<Commit> v{{"e", {"d"}}, {"d", {"c"}, true}, {"c", {"b"}, true},
                                        {"s", {"b"}}, {"b", {"a"}, true}, {"a", {"cut"}, true}};
            const Graph g = layout(v, "e", true);
            requireContinuous(g);
            require(g.rows.size() == 4, "the run of two is folded");
            require(row(g, "e").folded == 2, "and counted above it");
            require(row(g, "b").folded == 0 && row(g, "a").folded == 0, "the others stay");
            require(layout(v, "e", false).rows.size() == v.size(), "or shown when asked for");
        }
        require(layout({}, "", true).rows.empty(), "no history, no rows");
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
    std::cout << "version lanes ok\n";
    return 0;
}
