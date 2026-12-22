// Name matching for command search (command_search.cpp). GL-free so host tests can cover it.
#pragma once

#include <string_view>

namespace ui {

// How well `query` matches an entry: lower is better, -1 is no match. Case and punctuation are
// ignored, and the shortened words on ribbon labels also match in full ("Ref. Plane" is found by
// "reference plane"). `aliases` holds other names separated by '|'; `place` says where the entry
// lives (its tab and group) and only ever gives a weak match.
//   0 the whole name   1 the start of a name   2 each word starts a word of one name
//   3 as 2, with some words from the place     4 text inside a name
int commandMatchRank(std::string_view query, std::string_view label, std::string_view aliases,
                     std::string_view place);

// Other names for a ribbon command, mostly SolidWorks ones, separated by '|'. "" when it has none.
std::string_view commandAliases(std::string_view cmdId);

}  // namespace ui
