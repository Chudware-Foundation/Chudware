#include "version_lanes.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace ui::plmlanes {
namespace {

// Drop quiet versions that only sit between one newer and one older version.
std::vector<Commit> foldRuns(const std::vector<Commit>& commits,
                             std::unordered_map<std::string, int>& folded) {
    std::unordered_map<std::string, const Commit*> byId;
    std::unordered_map<std::string, int> children;
    for (const auto& c : commits) {
        byId[c.id] = &c;
        for (const auto& p : c.parents) ++children[p];
    }
    const auto hidden = [&](const std::string& id) {
        const auto it = byId.find(id);
        return it != byId.end() && it->second->quiet && it->second->parents.size() == 1 &&
               children[id] == 1 && byId.count(it->second->parents.front()) != 0;
    };
    std::vector<Commit> out;
    for (const auto& c : commits) {
        if (hidden(c.id)) continue;
        Commit kept = c;
        for (size_t i = 0; i < kept.parents.size(); ++i) {
            while (hidden(kept.parents[i])) {
                if (i == 0) ++folded[c.id];
                kept.parents[i] = byId[kept.parents[i]]->parents.front();
            }
        }
        out.push_back(std::move(kept));
    }
    return out;
}

// Number the branches from the oldest up, so a new one does not recolor those before it.
void orderColors(Graph& graph, int colors) {
    std::vector<size_t> oldest((size_t)colors, graph.rows.size());   // row a branch began at
    for (size_t i = 0; i < graph.rows.size(); ++i) oldest[(size_t)graph.rows[i].color] = i;
    std::vector<int> order, rank((size_t)colors, 0);
    for (int c = 1; c < colors; ++c) order.push_back(c);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        return oldest[(size_t)a] > oldest[(size_t)b];
    });
    for (size_t i = 0; i < order.size(); ++i) rank[(size_t)order[i]] = (int)i + 1;
    for (auto& row : graph.rows) {
        row.color = rank[(size_t)row.color];
        for (auto* half : {&row.top, &row.bottom})
            for (auto& line : *half) line.color = rank[(size_t)line.color];
    }
}

}  // namespace

Graph layout(const std::vector<Commit>& all, const std::string& mainTip, bool foldQuiet) {
    std::unordered_map<std::string, int> folded;
    const std::vector<Commit> commits = foldQuiet ? foldRuns(all, folded) : all;

    std::unordered_map<std::string, const Commit*> byId;
    for (const auto& c : commits) byId[c.id] = &c;
    std::unordered_set<std::string> mainLine;
    for (std::string id = mainTip; byId.count(id) && mainLine.insert(id).second;) {
        const auto& parents = byId[id]->parents;
        id = parents.empty() ? std::string() : parents.front();
    }

    struct Lane { std::string waitsFor; int color = 0; };   // empty = free
    std::vector<Lane> lanes(1);                              // lane 0 belongs to the main line
    int nextColor = 1;
    const auto claim = [&](const std::string& id) {
        size_t lane = 0;
        if (!mainLine.count(id)) {
            lane = 1;
            while (lane < lanes.size() && !lanes[lane].waitsFor.empty()) ++lane;
            if (lane == lanes.size()) lanes.emplace_back();
        }
        lanes[lane] = {id, lane == 0 ? 0 : nextColor++};
        return (int)lane;
    };

    Graph graph;
    graph.rows.reserve(commits.size());
    for (const auto& c : commits) {
        Row row;
        row.id = c.id;
        row.folded = folded.count(c.id) ? folded[c.id] : 0;
        const auto waiting = [&](const Lane& l) { return l.waitsFor == c.id; };
        const auto first = std::find_if(lanes.begin(), lanes.end(), waiting);
        const bool tip = first == lanes.end();
        row.lane = mainLine.count(c.id) ? 0 : tip ? claim(c.id) : (int)(first - lanes.begin());
        if (row.lane == 0) lanes[0].color = 0;
        for (size_t k = 0; k < lanes.size(); ++k) {
            if (lanes[k].waitsFor.empty() || (tip && (int)k == row.lane)) continue;
            const bool joins = waiting(lanes[k]);
            row.top.push_back({(int)k, joins ? row.lane : (int)k, lanes[k].color});
            if (joins && (int)k != row.lane) lanes[k].waitsFor.clear();
        }
        row.color = lanes[(size_t)row.lane].color;
        for (size_t k = 0; k < lanes.size(); ++k)
            if (!lanes[k].waitsFor.empty() && (int)k != row.lane)
                row.bottom.push_back({(int)k, (int)k, lanes[k].color});
        lanes[(size_t)row.lane].waitsFor.clear();
        for (size_t p = 0; p < c.parents.size(); ++p) {
            const std::string& parent = c.parents[p];
            int to = row.lane;
            if (p == 0) {
                lanes[(size_t)to] = {parent, row.color};   // the branch carries on in its lane
            } else {
                const auto there = std::find_if(lanes.begin(), lanes.end(), [&](const Lane& l) {
                    return l.waitsFor == parent;
                });
                to = there != lanes.end() ? (int)(there - lanes.begin()) : claim(parent);
            }
            row.bottom.push_back({row.lane, to, lanes[(size_t)to].color});
        }
        graph.lanes = std::max(graph.lanes, (int)lanes.size());
        graph.rows.push_back(std::move(row));
    }
    orderColors(graph, nextColor);
    return graph;
}

}  // namespace ui::plmlanes
