// What a study record keeps of its last result once the document is closed: the headline
// (result_summary) and the warnings that belong to it. The two are saved, shown and dropped
// together, so a reopened number never stands without its warning. No GUI types: host/tests.
#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace ui::savedresult {

// Everything the solver, not the user, writes into a study record. It describes the setup it
// was solved with and goes when that setup changes.
inline constexpr const char *kKeys[] = {
    "results",      "result",    "result_summary", "summary", "warnings", "warning", "mesh_quality",
    "reactions",    "provenance", "advisor",       "n_nodes", "n_elems",  "n_dof",
    "freqs_hz"};

inline void erase(nlohmann::json &record) {
  for (const char *key : kKeys)
    record.erase(key);
}

// A run that gave no result: its headline says why, and an older result's warnings do not apply.
inline bool noResult(const std::string &headline) {
  for (const char *word : {"failed", "cancelled", "discarded"})
    if (headline.find(word) != std::string::npos)
      return true;
  return headline.rfind("Contact:", 0) == 0;
}

// The warnings of a record or solver reply. Copilot tools keep some inside `results`; the flow
// solver sends one text under `warning`.
inline std::vector<std::string> warnings(const nlohmann::json &record) {
  std::vector<std::string> out;
  const auto child = [](const nlohmann::json *in, const char *key) -> const nlohmann::json * {
    if (!in || !in->is_object())
      return nullptr;
    const auto it = in->find(key);
    return it == in->end() ? nullptr : &*it;
  };
  const nlohmann::json *list = child(&record, "warnings");
  if (!list)
    list = child(child(&record, "results"), "warnings");
  if (list && list->is_array())
    for (const auto &item : *list)
      if (item.is_string())
        out.push_back(item.get<std::string>());
  const nlohmann::json *one = child(&record, "warning");
  if (!one)
    one = child(child(&record, "results"), "warning");
  if (one && one->is_string() && !one->get_ref<const std::string &>().empty())
    out.push_back(one->get<std::string>());
  return out;
}

inline void setWarnings(nlohmann::json &record, const std::string &headline,
                        const std::vector<std::string> &list) {
  if (list.empty() || noResult(headline))
    record.erase("warnings");
  else
    record["warnings"] = list;
}

} // namespace ui::savedresult
