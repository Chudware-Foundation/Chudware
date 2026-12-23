// Results from linear elements. They read far too low, so the engine sends them as a draft: the
// numbers with a `draft` sentence and no safety factor, or for a saved study a `results` object
// that carries it. No GUI types: host/tests.
#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace ui::draftnote {

// The sentence in a solver summary or in the saved `results` of a study; "" when it is no draft.
inline std::string text(const nlohmann::json &values) {
  if (!values.is_object())
    return {};
  const auto it = values.find("draft");
  return it != values.end() && it->is_string() ? it->get<std::string>() : std::string();
}
inline std::string ofStudy(const nlohmann::json &record) {
  return record.is_object() && record.contains("results") ? text(record["results"])
                                                          : std::string();
}

// The saved one-line result without its safety factor, which older versions wrote at the end.
inline std::string withoutSafety(const std::string &summary) {
  for (const char *part : {" \xc2\xb7 min FoS", " | min FoS"})
    if (const auto at = summary.find(part); at != std::string::npos)
      return summary.substr(0, at);
  return summary;
}

// One or two words for a status chip. An older result may not say which elements it used.
inline const char *chip(const std::string &draft) {
  return draft.rfind("Draft", 0) == 0 ? "Draft" : "Solve again";
}

// Plotted fields that judge the part. Contours saved by older versions still hold them.
inline bool judges(const std::string &field) {
  return field.rfind("fos", 0) == 0 || field == "fatigue_fos" || field == "life_log10";
}

// Topology optimization always uses linear elements: its part needs a static study, unless the run
// had no stress or movement in it.
inline bool checkOptimized(const std::string &physics) {
  return physics != "thermal" && physics != "flow" && physics != "cht";
}

// The study is being solved again: the marked numbers of its last solve no longer count.
inline void forget(nlohmann::json &record) {
  if (!record.is_object())
    return;
  if (!ofStudy(record).empty())
    record.erase("results");
  record.erase("result_mesh_type");
}

// Save with the study which elements the solver really used. The mesh advisor may choose other
// ones than the setting.
inline void keep(nlohmann::json &record, const std::string &meshType, const std::string &draft) {
  if (!record.is_object())
    return;
  forget(record);
  if (!meshType.empty())
    record["result_mesh_type"] = meshType;
  if (!draft.empty())
    record["results"] = {{"draft", draft}};
}

} // namespace ui::draftnote
