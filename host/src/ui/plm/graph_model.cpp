// PLM product map — model and layout (see graph_model.h).
#include "graph_model.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <map>
#include <numeric>
#include <tuple>

namespace ui::plmmap {
namespace {

// A file of the project, by id: "doc:<path>" or "file:<path>", behind "<project>/" when it
// comes from a linked project. The kind cannot tell: a placed instance of a part is a "part".
bool isDocument(const std::string& id) {
    const size_t colon = id.find(':');
    if (colon == std::string::npos) return false;
    const size_t slash = id.rfind('/', colon);
    const size_t from = slash == std::string::npos ? 0 : slash + 1;
    const std::string scheme = id.substr(from, colon - from);
    return scheme == "doc" || scheme == "file";
}

std::string stem(const std::string& path) {
    const size_t cut = path.find_last_of("/\\");
    std::string name = cut == std::string::npos ? path : path.substr(cut + 1);
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) name.resize(dot);
    return name;
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// How a raw edge between two files reads left to right. `flip` when the raw edge points from
// the drawing to the part it documents. False = not a relation between files.
bool classify(const RawEdge& e, Link& link, bool& flip) {
    flip = true;
    if (e.kind == "DOCUMENTS")    { link = Link::Drawing;     return true; }
    if (e.kind == "SIMULATES")    { link = Link::Study;       return true; }
    if (e.kind == "MANUFACTURES") { link = Link::Toolpaths;   return true; }
    if (e.kind == "DERIVES_FROM") { link = Link::DerivedFrom; return true; }
    // Two unrelated parts that happen to both be 60 mm tall are not connected.
    if (e.kind == "REFERENCES")   { link = Link::Reference;   return e.via != "shared_value"; }
    // Links somebody drew by hand keep whatever kind they chose.
    if (!e.linkId.empty())        { link = Link::Reference;   return true; }
    return false;
}

}  // namespace

Map build(const std::vector<RawNode>& nodes, const std::vector<RawEdge>& edges) {
    Map m;
    std::unordered_map<std::string, const RawNode*> raw;
    raw.reserve(nodes.size());
    for (const auto& n : nodes) {
        raw[n.id] = &n;
        if (!isDocument(n.id) || m.byId.count(n.id)) continue;
        Item it;
        it.id = n.id; it.path = n.path; it.kind = n.kind;
        it.name = n.path.empty() ? n.label : stem(n.path);
        it.contentHash = n.contentHash; it.itemId = n.itemId; it.partNumber = n.partNumber;
        it.lifecycle = n.lifecycle; it.project = n.project;
        it.materials = n.materials; it.keywords = n.keywords; it.mtime = n.mtime;
        it.isFile = n.kind == "file";
        m.byId.emplace(n.id, 0);
        m.items.push_back(std::move(it));
    }
    // The service lists nodes in whatever order it read them, which changes between reads.
    std::sort(m.items.begin(), m.items.end(), [](const Item& x, const Item& y) {
        const std::string a = lower(x.name), b = lower(y.name);
        return a != b ? a < b : x.id < y.id;
    });
    for (size_t i = 0; i < m.items.size(); ++i) m.byId[m.items[i].id] = (int)i;

    // Everything finer than a file belongs to the file that contains it.
    std::unordered_map<std::string, std::string> parent;
    for (const auto& e : edges)
        if (e.kind == "CONTAINS") parent.emplace(e.dst, e.src);
    const auto owner = [&](const std::string& id) {
        std::string cur = id;
        for (int hop = 0; hop < 64; ++hop) {
            if (auto it = m.byId.find(cur); it != m.byId.end()) return it->second;
            const auto up = parent.find(cur);
            if (up == parent.end()) break;
            cur = up->second;
        }
        // Nodes without a CONTAINS chain still name their file.
        if (auto r = raw.find(id); r != raw.end() && !r->second->docId.empty())
            for (const std::string& key : {r->second->docId, "doc:" + r->second->docId})
                if (auto it = m.byId.find(key); it != m.byId.end()) return it->second;
        return -1;
    };

    // Uses: an assembly's BOM line states the quantity; without one, count its instances.
    struct Tally { int stated = 0, instances = 0; };
    std::map<std::pair<int, int>, Tally> uses;
    std::map<std::tuple<int, int, Link, std::string>, Edge> others;
    for (const auto& e : edges) {
        if (e.kind == "INSTANCE_OF") {
            const auto dst = m.byId.find(e.dst);
            const int src = owner(e.src);
            if (dst == m.byId.end() || src < 0 || src == dst->second) continue;
            Tally& t = uses[{src, dst->second}];
            const auto r = raw.find(e.src);
            if (r != raw.end() && r->second->kind == "bom_item")
                t.stated += std::max(1, r->second->quantity);
            else
                ++t.instances;
            continue;
        }
        Link link; bool flip;
        if (!classify(e, link, flip)) continue;
        int from = owner(e.src), to = owner(e.dst);
        if (from < 0 || to < 0 || from == to) continue;
        if (flip) std::swap(from, to);
        others.emplace(std::make_tuple(from, to, link, e.linkId),
                       Edge{from, to, link, 1, e.note, e.linkId});
    }
    for (const auto& [k, t] : uses)
        m.edges.push_back(Edge{k.first, k.second, Link::Uses,
                               std::max(1, t.stated ? t.stated : t.instances), "", ""});
    // One reason to connect two files is enough: a reference adds nothing to a stated use.
    for (auto& [k, e] : others) {
        const bool known = e.linkId.empty() && e.link == Link::Reference &&
            (uses.count({e.from, e.to}) || uses.count({e.to, e.from}));
        if (!known) m.edges.push_back(std::move(e));
    }
    for (int i = 0; i < (int)m.edges.size(); ++i) {
        const Edge& e = m.edges[i];
        const bool u = e.link == Link::Uses;
        (u ? m.items[e.from].uses : m.items[e.from].outputs).push_back(i);
        (u ? m.items[e.to].usedBy : m.items[e.to].sources).push_back(i);
    }
    for (auto& it : m.items) {
        it.loose = it.uses.empty() && it.usedBy.empty() && it.outputs.empty() &&
                   it.sources.empty();
        if (it.loose && it.isFile) ++m.looseFiles;
    }
    return m;
}

namespace {

void walk(const Map& m, int start, bool up, std::unordered_set<int>& seen) {
    std::vector<int> todo{start};
    while (!todo.empty()) {
        const int i = todo.back(); todo.pop_back();
        for (int e : up ? m.items[i].usedBy : m.items[i].uses) {
            const int next = up ? m.edges[e].from : m.edges[e].to;
            if (seen.insert(next).second) todo.push_back(next);
        }
    }
}

}  // namespace

std::unordered_set<int> affectedBy(const Map& m, int item) {
    std::unordered_set<int> out;
    if (item < 0 || item >= (int)m.items.size()) return out;
    std::vector<int> todo{item};
    const auto add = [&](int i) { if (i != item && out.insert(i).second) todo.push_back(i); };
    while (!todo.empty()) {
        const int i = todo.back(); todo.pop_back();
        for (int e : m.items[i].usedBy) add(m.edges[e].from);
        for (int e : m.items[i].outputs) add(m.edges[e].to);
    }
    return out;
}

std::unordered_set<int> related(const Map& m, int item) {
    std::unordered_set<int> out;
    if (item < 0 || item >= (int)m.items.size()) return out;
    out.insert(item);
    std::unordered_set<int> up, down;
    walk(m, item, true, up);
    walk(m, item, false, down);
    out.insert(up.begin(), up.end());
    out.insert(down.begin(), down.end());
    for (int e : m.items[item].outputs) out.insert(m.edges[e].to);
    for (int e : m.items[item].sources) out.insert(m.edges[e].from);
    return out;
}

int find(const Map& m, const std::string& query) {
    if (query.empty()) return -1;
    if (auto it = m.byId.find(query); it != m.byId.end()) return it->second;
    const std::string q = lower(query), qs = lower(stem(query));
    int part = -1;
    for (int i = 0; i < (int)m.items.size(); ++i) {
        const Item& it = m.items[i];
        const std::string p = lower(it.path), n = lower(it.name);
        if (p == q || n == q || n == qs) return i;
        if (part < 0 && n.find(q) != std::string::npos) part = i;
    }
    return part;
}

std::unordered_set<std::string> defaultCollapsed(const Map& m, size_t fits) {
    std::unordered_set<std::string> out;
    size_t linked = 0;
    for (const auto& it : m.items) linked += !it.loose;
    if (linked <= fits) return out;
    for (const auto& it : m.items)
        if (!it.uses.empty() && !it.usedBy.empty()) out.insert(it.id);
    return out;
}

// ---- layout -------------------------------------------------------------------------------------

namespace {

// A card, or a bend where a line passes through a column it does not stop in.
struct Slot {
    int   item = -1;
    int   column = 0;
    float h = 0, y = 0;                 // y = center
    std::vector<int> left, right;       // neighbouring slots
};

// Centers closest to `want` (least squares) that keep the order and the minimum distances.
void separate(std::vector<Slot>& slots, const std::vector<int>& order,
              const std::vector<float>& want, float gap) {
    struct Block { double sum; int n; int first; };
    std::vector<float> offset(order.size(), 0.0f);
    std::vector<Block> blocks;
    for (size_t i = 0; i < order.size(); ++i) {
        if (i) offset[i] = offset[i - 1] +
                           (slots[order[i - 1]].h + slots[order[i]].h) * 0.5f + gap;
        blocks.push_back({(double)want[i] - offset[i], 1, (int)i});
        while (blocks.size() > 1) {
            const Block& b = blocks.back();
            Block& a = blocks[blocks.size() - 2];
            if (a.sum / a.n <= b.sum / b.n) break;
            a.sum += b.sum; a.n += b.n;
            blocks.pop_back();
        }
    }
    for (const Block& b : blocks)
        for (int i = b.first; i < b.first + b.n; ++i)
            slots[order[i]].y = (float)(b.sum / b.n) + offset[i];
}

}  // namespace

Layout layout(const Map& m, const View& v, const Size& s) {
    Layout out;
    const int n = (int)m.items.size();
    const std::unordered_set<int> focus =
        v.focus >= 0 && v.focus < n ? related(m, v.focus) : std::unordered_set<int>();
    const auto wanted = [&](int i) { return focus.empty() || focus.count(i) > 0; };

    // Which items are on the map: everything reachable from a top-level item without passing
    // through a folded assembly, then the outputs of what is visible.
    std::vector<char> shown(n, 0);
    std::vector<int> todo;
    const auto show = [&](int i) { if (!shown[i] && wanted(i)) { shown[i] = 1; todo.push_back(i); } };
    const auto drainStructure = [&] {
        while (!todo.empty()) {
            const int i = todo.back(); todo.pop_back();
            if (v.collapsed.count(m.items[i].id)) continue;
            for (int e : m.items[i].uses) show(m.edges[e].to);
        }
    };
    for (int i = 0; i < n; ++i) {
        const Item& it = m.items[i];
        if (!it.loose && it.usedBy.empty() && (!it.uses.empty() || it.sources.empty())) show(i);
    }
    if (v.focus >= 0 && v.focus < n) show(v.focus);
    drainStructure();
    // A cycle has no top: enter it at its first member rather than hiding all of it.
    for (int i = 0; i < n; ++i) {
        if (shown[i] || m.items[i].loose || m.items[i].uses.empty()) continue;
        std::unordered_set<int> up;
        walk(m, i, true, up);
        if (!up.count(i)) continue;
        if (std::none_of(up.begin(), up.end(), [&](int u) { return shown[u] != 0; })) {
            show(i);
            drainStructure();
        }
    }
    for (bool grew = true; grew;) {
        grew = false;
        for (const Edge& e : m.edges)
            if (e.link != Link::Uses && shown[e.from] && !shown[e.to] && wanted(e.to) &&
                m.items[e.to].usedBy.empty()) {
                shown[e.to] = 1;
                grew = true;
            }
    }

    // Columns. Assemblies sit at their longest distance from the top, parts share the next
    // column, and what is made from them comes last.
    std::vector<int> depth(n, 0);
    for (int pass = 0; pass < 32; ++pass) {       // a cycle stops at the pass limit
        bool moved = false;
        for (const Edge& e : m.edges)
            if (e.link == Link::Uses && shown[e.from] && shown[e.to] &&
                !m.items[e.to].uses.empty() && depth[e.to] < depth[e.from] + 1) {
                depth[e.to] = depth[e.from] + 1;
                moved = true;
            }
        if (!moved) break;
    }
    const auto isAssembly = [&](int i) { return !m.items[i].uses.empty() ||
                                                m.items[i].kind == "assembly"; };
    const auto isOutput = [&](int i) {
        const Item& it = m.items[i];
        return it.uses.empty() && it.usedBy.empty() && !it.sources.empty() &&
               it.kind != "part" && it.kind != "assembly";
    };
    int deepest = -1;
    bool parts = false, outputs = false;
    for (int i = 0; i < n; ++i) {
        if (!shown[i]) continue;
        if (isOutput(i)) outputs = true;
        else if (isAssembly(i)) deepest = std::max(deepest, depth[i]);
        else parts = true;
    }
    const int partCol = deepest + 1, outCol = partCol + (parts ? 1 : 0);
    std::vector<Slot> slots;
    std::vector<int> slotOf(n, -1);
    for (int i = 0; i < n; ++i) {
        if (!shown[i]) continue;
        Slot sl;
        sl.item = i;
        sl.h = s.cardH;
        sl.column = isOutput(i) ? outCol : isAssembly(i) ? depth[i] : partCol;
        slotOf[i] = (int)slots.size();
        slots.push_back(std::move(sl));
    }
    const int columns = outCol + (outputs ? 1 : 0);

    // Lines that skip columns get a slot in each one they cross, so they route between cards.
    struct Chain { int edge; std::vector<int> slots; };
    std::vector<Chain> chains;
    for (int ei = 0; ei < (int)m.edges.size(); ++ei) {
        const Edge& e = m.edges[ei];
        if (!shown[e.from] || !shown[e.to]) continue;
        const int a = slotOf[e.from], b = slotOf[e.to];
        Chain c{ei, {a}};
        const int ca = slots[a].column, cb = slots[b].column;
        for (int col = ca + 1; col < cb; ++col) {
            Slot bend;
            bend.column = col;
            bend.h = 6.0f;
            c.slots.push_back((int)slots.size());
            slots.push_back(bend);
        }
        c.slots.push_back(b);
        if (ca < cb)
            for (size_t i = 1; i < c.slots.size(); ++i) {
                slots[c.slots[i - 1]].right.push_back(c.slots[i]);
                slots[c.slots[i]].left.push_back(c.slots[i - 1]);
            }
        chains.push_back(std::move(c));
    }

    // Start in reading order (depth first from the top), then settle crossings.
    std::vector<std::vector<int>> order(std::max(columns, 0));
    std::vector<char> placed(slots.size(), 0);
    std::vector<int> roots;
    for (int i = 0; i < (int)slots.size(); ++i)
        if (slots[i].item >= 0) roots.push_back(i);
    std::stable_sort(roots.begin(), roots.end(), [&](int a, int b) {
        if (slots[a].column != slots[b].column) return slots[a].column < slots[b].column;
        return lower(m.items[slots[a].item].name) < lower(m.items[slots[b].item].name);
    });
    const std::function<void(int)> visit = [&](int i) {
        if (placed[i]) return;
        placed[i] = 1;
        order[slots[i].column].push_back(i);
        for (int r : slots[i].right) visit(r);
    };
    for (int r : roots) visit(r);

    std::vector<float> rank(slots.size(), 0.0f);
    const auto rerank = [&] {
        for (const auto& col : order)
            for (size_t i = 0; i < col.size(); ++i) rank[col[i]] = (float)i;
    };
    const auto mean = [](const std::vector<int>& closest, const auto& value, float fallback) {
        if (closest.empty()) return fallback;
        float sum = 0;
        for (int k : closest) sum += value(k);
        return sum / (float)closest.size();
    };
    const auto crossings = [&] {
        long total = 0;
        for (const auto& col : order) {
            std::vector<std::pair<float, float>> lines;
            for (int i : col)
                for (int r : slots[i].right) lines.push_back({rank[i], rank[r]});
            if (lines.size() > 1200) return -1L;   // too many to count; see below
            for (size_t a = 0; a < lines.size(); ++a)
                for (size_t b = a + 1; b < lines.size(); ++b)
                    total += (lines[a].first - lines[b].first) *
                             (lines[a].second - lines[b].second) < 0;
        }
        return total;
    };
    rerank();
    auto best = order;
    long fewest = crossings();
    for (int sweep = 0; sweep < 12 && fewest != 0; ++sweep) {
        const bool forward = sweep % 2 == 0;
        for (int k = 0; k < columns; ++k) {
            auto& col = order[forward ? k : columns - 1 - k];
            std::vector<std::pair<float, int>> keyed;
            for (int i : col)
                keyed.push_back({mean(forward ? slots[i].left : slots[i].right,
                                      [&](int j) { return rank[j]; }, rank[i]), i});
            std::stable_sort(keyed.begin(), keyed.end(),
                             [](const auto& a, const auto& b) { return a.first < b.first; });
            for (size_t i = 0; i < col.size(); ++i) {
                col[i] = keyed[i].second;
                rank[col[i]] = (float)i;
            }
        }
        const long now = crossings();
        // Without a count every sweep is taken on trust: they rarely make things worse.
        if (now < 0 || now < fewest) { fewest = now; best = order; }
    }
    order = best;

    // Pull every card towards the middle of what it connects to.
    for (auto& col : order) {
        float y = 0;
        for (int i : col) { slots[i].y = y + slots[i].h * 0.5f; y += slots[i].h + s.gapY; }
    }
    for (int pass = 0; pass < 24; ++pass) {
        const bool fromLeft = pass % 2 == 1;
        for (int k = 0; k < columns; ++k) {
            const auto& col = order[fromLeft ? k : columns - 1 - k];
            std::vector<float> want;
            for (int i : col) {
                const auto y = [&](int j) { return slots[j].y; };
                const auto& closest = fromLeft ? slots[i].left : slots[i].right;
                const auto& other = fromLeft ? slots[i].right : slots[i].left;
                want.push_back(mean(closest.empty() ? other : closest, y, slots[i].y));
            }
            separate(slots, col, want, s.gapY);
        }
    }
    float top = 0, bottom = 0;
    bool first = true;
    for (const Slot& sl : slots) {
        top = first ? sl.y - sl.h * 0.5f : std::min(top, sl.y - sl.h * 0.5f);
        bottom = first ? sl.y + sl.h * 0.5f : std::max(bottom, sl.y + sl.h * 0.5f);
        first = false;
    }

    const float step = s.cardW + s.gapX;
    for (int c = 0; c < columns; ++c) {
        Column col;
        col.x = c * step;
        if (outputs && c == outCol) col.title = "Drawings and files";
        else if (parts && c == partCol) col.title = "Parts";
        else if (c == 0) col.title = "Products";
        else col.title = deepest > 1 ? "Sub-assemblies, level " + std::to_string(c)
                                     : "Sub-assemblies";
        out.columns.push_back(std::move(col));
    }
    const auto addCard = [&](int item, int column, float x, float y) {
        Placed p;
        p.item = item; p.column = column; p.x = x; p.y = y;
        if (v.collapsed.count(m.items[item].id)) p.hidden = (int)m.items[item].uses.size();
        out.slot[item] = (int)out.cards.size();
        out.cards.push_back(p);
        out.width = std::max(out.width, x + s.cardW);
        out.height = std::max(out.height, y + s.cardH);
    };
    for (const Slot& sl : slots)
        if (sl.item >= 0) addCard(sl.item, sl.column, sl.column * step, sl.y - sl.h * 0.5f - top);
    for (const Chain& c : chains) {
        Route r;
        r.edge = c.edge;
        const Slot& a = slots[c.slots.front()];
        const Slot& b = slots[c.slots.back()];
        const bool forward = a.column < b.column;
        r.via.push_back({a.column * step + s.cardW, a.y - top});
        for (size_t i = 1; i + 1 < c.slots.size(); ++i) {
            const Slot& mid = slots[c.slots[i]];
            r.via.push_back({mid.column * step, mid.y - top});
            r.via.push_back({mid.column * step + s.cardW, mid.y - top});
        }
        // Between two cards of one column the line leaves and returns on the right.
        r.via.push_back({b.column * step + (forward ? 0.0f : s.cardW), b.y - top});
        out.routes.push_back(std::move(r));
    }

    // What nothing connects to sits below, in rows, so it never tangles the structure.
    std::vector<int> loose;
    if (focus.empty())
        for (int i = 0; i < n; ++i)
            if (m.items[i].loose && (!m.items[i].isFile || v.looseFiles)) loose.push_back(i);
    if (!loose.empty()) {
        std::stable_sort(loose.begin(), loose.end(), [&](int a, int b) {
            if (m.items[a].isFile != m.items[b].isFile) return !m.items[a].isFile;
            return lower(m.items[a].name) < lower(m.items[b].name);
        });
        const float looseStep = s.cardW + s.gapY;
        const int perRow = std::max(3, (int)((out.width + s.gapY) / looseStep));
        const float y0 = slots.empty() ? s.looseGap * 0.5f : bottom - top + s.looseGap;
        out.looseY = y0;
        for (size_t i = 0; i < loose.size(); ++i)
            addCard(loose[i], -1, (i % perRow) * looseStep,
                    y0 + (i / perRow) * (s.cardH + s.gapY));
    }
    return out;
}

}  // namespace ui::plmmap
