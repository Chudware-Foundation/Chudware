// PLM product map — the model and layout behind the Product map page. No ImGui, no GL, no RPC.
//
// cad_graph_get answers with everything the graph service knows: features, sketches, mates,
// one node per placed instance, one per BOM line. People ask a smaller question, "what is this
// built from, and what else does it affect". build() folds that raw graph onto the project's
// files, and layout() places them left to right:
//
//     Products | Sub-assemblies (one column per level) | Parts | Drawings, studies, files
//
// The layout is deterministic: the same project always draws the same way, so a person can
// learn where things are. Nothing about it is persisted.
#pragma once

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ui::plmmap {

// ---- raw graph (parsed from cad_graph_get) -----------------------------------------------------

struct RawNode {
    std::string id, kind, label, path, docId;
    std::string contentHash, itemId, partNumber, lifecycle, project;
    std::vector<std::string> materials, keywords;
    double mtime = 0.0;
    int    quantity = 0;              // bom_item only; 0 = not stated
};
struct RawEdge {
    std::string src, dst, kind, via, note, linkId;
};

// ---- the map -----------------------------------------------------------------------------------

// Why two files are connected. Uses is the product structure; every other kind hangs off it.
enum class Link { Uses, Drawing, Study, Toolpaths, DerivedFrom, Reference };

struct Item {
    std::string id, path, name, kind;     // kind: part | assembly | drawing | cam | ... | file
    std::string contentHash, itemId, partNumber, lifecycle, project;
    std::vector<std::string> materials, keywords;
    double mtime = 0.0;
    bool   isFile  = false;               // a plain project file, not a design
    bool   loose   = false;               // nothing connects to it
    std::vector<int> uses, usedBy;        // edge indices (Link::Uses)
    std::vector<int> outputs, sources;    // edge indices (every other link), away / towards
};
// Drawn from left to right: `from` is what `to` is made for or out of, i.e. assembly -> part,
// part -> its drawing.
struct Edge {
    int  from = -1, to = -1;
    Link link = Link::Uses;
    int  count = 1;                       // how many times `from` uses `to`
    std::string note, linkId;             // a link somebody added by hand
};
struct Map {
    std::vector<Item> items;
    std::vector<Edge> edges;
    std::unordered_map<std::string, int> byId;
    int looseFiles = 0;                   // plain files nothing connects to
};
Map build(const std::vector<RawNode>& nodes, const std::vector<RawEdge>& edges);

// Items that would be affected by a change to `item`: every assembly above it and everything
// drawn, simulated or derived from any of those. Excludes `item` itself.
std::unordered_set<int> affectedBy(const Map& m, int item);
// `item`, everything it is built from, everything built from it, and their direct outputs.
std::unordered_set<int> related(const Map& m, int item);
// The item a name, a file stem, a path or an id refers to (-1 = none).
int find(const Map& m, const std::string& query);

// ---- layout -------------------------------------------------------------------------------------

struct View {
    std::unordered_set<std::string> collapsed;   // assemblies whose contents are folded away
    bool looseFiles = false;                     // also place plain files nothing connects to
    int  focus = -1;                             // show only related(focus)
};
struct Size {                                    // logical units
    float cardW = 216, cardH = 66, gapX = 84, gapY = 16, looseGap = 72;
};
struct Point { float x = 0, y = 0; };
struct Column { std::string title; float x = 0; };
struct Placed { int item = -1, column = 0; float x = 0, y = 0; int hidden = 0; };   // top-left
struct Route { int edge = -1; std::vector<Point> via; };   // from card edge to card edge
struct Layout {
    std::vector<Placed> cards;
    std::vector<Route>  routes;
    std::vector<Column> columns;
    std::unordered_map<int, int> slot;           // item -> cards index
    float width = 0, height = 0;
    float looseY = -1;                           // top of the "not connected" block (-1 = none)
};
Layout layout(const Map& m, const View& v, const Size& s = Size());

// Assemblies to fold when a project is first opened: none while it fits on a screen,
// every sub-assembly once it no longer does.
std::unordered_set<std::string> defaultCollapsed(const Map& m, size_t fits = 40);

}  // namespace ui::plmmap
