// PLM product map: folding the raw graph onto files, and the layered layout.
#include "ui/plm/graph_model.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using namespace ui::plmmap;

static void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
static RawNode node(const std::string& kind, const std::string& id, const std::string& path = "",
                    int quantity = 0) {
    RawNode n;
    n.kind = kind; n.id = id; n.path = path; n.label = id; n.quantity = quantity;
    return n;
}
static RawEdge edge(const std::string& src, const std::string& kind, const std::string& dst,
                    const std::string& via = "", const std::string& linkId = "") {
    RawEdge e;
    e.src = src; e.kind = kind; e.dst = dst; e.via = via; e.linkId = linkId;
    return e;
}

// arm = gripper + base; gripper = 2 x finger + body; a drawing documents the finger.
static Map arm(bool reversed = false) {
    std::vector<RawNode> n{
        node("assembly", "doc:arm", "arm.step+"), node("assembly", "doc:gripper", "gripper.step+"),
        node("part", "doc:finger", "parts/Gripper finger.step+"),
        node("part", "doc:body", "parts/body.step+"), node("part", "doc:base", "parts/base.step+"),
        node("part", "doc:spare", "parts/spare.step+"), node("drawing", "doc:sheet", "finger.dwg+"),
        node("file", "file:notes.md", "notes.md"), node("file", "file:pump.pdf", "pump.pdf"),
        node("feature", "feature:f1"), node("feature", "feature:f2"),
        node("bom_item", "bom:finger", "", 2), node("assembly", "instance:i1", "arm.step+"), node("part", "instance:i2", "arm.step+"),
        node("part", "instance:i3", "gripper.step+"), node("part", "instance:i4", "gripper.step+"), node("part", "instance:i5", "gripper.step+")};
    std::vector<RawEdge> e{
        edge("doc:arm", "CONTAINS", "instance:i1"), edge("instance:i1", "INSTANCE_OF", "doc:gripper"),
        edge("doc:arm", "CONTAINS", "instance:i2"), edge("instance:i2", "INSTANCE_OF", "doc:base"),
        edge("doc:gripper", "CONTAINS", "instance:i3"), edge("instance:i3", "INSTANCE_OF", "doc:finger"),
        edge("doc:gripper", "CONTAINS", "instance:i4"), edge("instance:i4", "INSTANCE_OF", "doc:finger"),
        edge("doc:gripper", "CONTAINS", "bom:finger"),
        edge("bom:finger", "INSTANCE_OF", "doc:finger"),
        edge("doc:gripper", "CONTAINS", "instance:i5"), edge("instance:i5", "INSTANCE_OF", "doc:body"),
        edge("doc:sheet", "DOCUMENTS", "doc:finger"),
        edge("doc:finger", "CONTAINS", "feature:f1"), edge("doc:base", "CONTAINS", "feature:f2"),
        edge("feature:f1", "REFERENCES", "feature:f2", "shared_value"),
        edge("file:pump.pdf", "REFERENCES", "doc:base", "", "l1")};
    if (reversed) {
        std::reverse(n.begin(), n.end());
        std::reverse(e.begin(), e.end());
    }
    return build(n, e);
}

static int at(const Map& m, const std::string& id) { return m.byId.at(id); }
static const Placed& card(const Map& m, const Layout& l, const std::string& id) {
    return l.cards[l.slot.at(at(m, id))];
}

static void testBuild() {
    const Map m = arm();
    require(m.items.size() == 9, "only files become items");
    int fingers = 0;
    for (const Edge& e : m.edges)
        if (e.link == Link::Uses && e.to == at(m, "doc:finger")) fingers = e.count;
    require(fingers == 2, "a stated BOM quantity is not added to the instances it counts");
    for (const Edge& e : m.edges)
        require(!(e.from == at(m, "doc:base") && e.to == at(m, "doc:finger")) &&
                !(e.from == at(m, "doc:finger") && e.to == at(m, "doc:base")),
                "equal numbers do not connect two parts");
    require(m.items[at(m, "doc:finger")].outputs.size() == 1, "a drawing hangs off its part");
    require(m.items[at(m, "doc:spare")].loose, "an unused part is loose");
    require(m.looseFiles == 1, "a file linked by hand is not loose");
    require(m.items[at(m, "doc:finger")].name == "Gripper finger", "names drop folder and type");
}

static void testQueries() {
    const Map m = arm();
    const auto hit = affectedBy(m, at(m, "doc:finger"));
    require(hit.count(at(m, "doc:gripper")) && hit.count(at(m, "doc:arm")) &&
            hit.count(at(m, "doc:sheet")) && !hit.count(at(m, "doc:base")) && hit.size() == 3,
            "a change reaches everything above it and its drawing");
    require(related(m, at(m, "doc:gripper")).count(at(m, "doc:finger")) &&
            !related(m, at(m, "doc:gripper")).count(at(m, "doc:base")),
            "siblings are not related");
    require(find(m, "gripper FINGER") == at(m, "doc:finger"), "find ignores case");
    require(find(m, "arm") == at(m, "doc:arm"), "an exact name wins over a substring");
    require(find(m, "nothing like it") == -1, "find reports a miss");
}

static void testLayout() {
    const Map m = arm();
    const Size s;
    Layout l = layout(m, View{}, s);
    require(l.columns.size() == 4, "products, sub-assemblies, parts, outputs");
    require(card(m, l, "doc:arm").column == 0 && card(m, l, "doc:gripper").column == 1 &&
            card(m, l, "doc:finger").column == 2 && card(m, l, "doc:base").column == 2 &&
            card(m, l, "doc:sheet").column == 3, "columns follow the structure");
    require(card(m, l, "doc:spare").y >= l.looseY && l.looseY > 0, "loose designs sit below");
    require(!l.slot.count(at(m, "file:notes.md")), "loose files stay hidden until asked for");
    for (size_t a = 0; a < l.cards.size(); ++a)
        for (size_t b = a + 1; b < l.cards.size(); ++b)
            require(std::fabs(l.cards[a].x - l.cards[b].x) >= s.cardW ||
                    std::fabs(l.cards[a].y - l.cards[b].y) >= s.cardH - 0.01f,
                    "cards never overlap");
    // arm -> base passes the sub-assembly column: its line must miss the gripper card.
    for (const Route& r : l.routes) {
        const Edge& e = m.edges[r.edge];
        if (e.from != at(m, "doc:arm") || e.to != at(m, "doc:base")) continue;
        require(r.via.size() == 4, "a long line bends through the column it crosses");
        const Placed g = card(m, l, "doc:gripper");
        require(r.via[1].y < g.y || r.via[1].y > g.y + s.cardH, "a line never crosses a card");
    }
    const Map other = arm(/*reversed=*/true);
    const Layout again = layout(other, View{}, s);
    for (const Placed& p : l.cards) {
        const Placed& q = card(other, again, m.items[p.item].id);
        require(p.x == q.x && p.y == q.y, "the map does not depend on the order files were read");
    }

    View v;
    v.collapsed.insert("doc:gripper");
    v.looseFiles = true;
    l = layout(m, v, s);
    require(!l.slot.count(at(m, "doc:finger")) && !l.slot.count(at(m, "doc:sheet")) &&
            card(m, l, "doc:gripper").hidden == 2, "folding hides the contents and counts them");
    require(l.slot.count(at(m, "file:notes.md")), "loose files appear on request");

    v = View{};
    v.focus = at(m, "doc:finger");
    l = layout(m, v, s);
    require(l.slot.count(at(m, "doc:arm")) && !l.slot.count(at(m, "doc:base")) && l.looseY < 0,
            "focus keeps only what is connected");
}

static void testAwkwardGraphs() {
    require(layout(build({}, {}), View{}).cards.empty(), "an empty project lays out to nothing");
    const Map loop = build({node("assembly", "doc:a", "a.step+"), node("assembly", "doc:b", "b.step+")},
                           {edge("doc:a", "INSTANCE_OF", "doc:b"), edge("doc:b", "INSTANCE_OF", "doc:a")});
    require(layout(loop, View{}).cards.size() == 2, "assemblies that contain each other still show");

    std::vector<RawNode> n{node("assembly", "doc:top", "top.step+")};
    std::vector<RawEdge> e;
    for (int a = 0; a < 12; ++a) {
        const std::string sub = "doc:sub" + std::to_string(a);
        n.push_back(node("assembly", sub, sub + ".step+"));
        e.push_back(edge("doc:top", "INSTANCE_OF", sub));
        for (int p = 0; p < 25; ++p) {
            const std::string part = sub + "p" + std::to_string(p);
            n.push_back(node("part", part, part + ".step+"));
            e.push_back(edge(sub, "INSTANCE_OF", part));
        }
    }
    const Map big = build(n, e);
    View v;
    v.collapsed = defaultCollapsed(big);
    require(v.collapsed.size() == 12, "a large project opens with its sub-assemblies folded");
    require(layout(big, v).cards.size() == 13, "so it opens on one screen");
    require(layout(big, View{}).cards.size() == big.items.size(), "and unfolds completely");
}

int main() {
    try {
        testBuild();
        testQueries();
        testLayout();
        testAwkwardGraphs();
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << "\n";
        return 1;
    }
    std::cout << "graph_model: all checks passed\n";
    return 0;
}
