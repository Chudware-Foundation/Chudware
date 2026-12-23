// What a study record keeps of its last result once the document is closed: the headline
// (result_summary), the warnings that belong to it and the solver's notes. They are saved, shown
// and dropped together, so a reopened number never stands without its warning. No GUI types:
// host/tests.
#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace ui::savedresult {

// Everything the solver, not the user, writes into a study record. It describes the setup it
// was solved with and goes when that setup changes.
inline constexpr const char *kKeys[] = {
    "results",      "result",    "result_summary", "summary", "warnings", "warning", "solver_notes",
    "mesh_quality", "reactions",  "provenance",     "advisor", "n_nodes",  "n_elems", "n_dof",
    "freqs_hz",     "joint_results"};

inline void erase(nlohmann::json &record) {
  for (const char *key : kKeys)
    record.erase(key);
}

// What the user set up: a record without its name and without anything a run wrote. A run is only
// valid for this setup, so a second run must not mistake the first one's result for a change.
inline nlohmann::json setup(nlohmann::json record) {
  for (const char *key : {"id", "name", "runs", "last_job", "last_run"})
    record.erase(key);
  erase(record);
  return record;
}

// A run that gave no result: its headline says why, and an older result's warnings do not apply.
inline bool noResult(const std::string &headline) {
  for (const char *word : {"failed", "cancelled", "discarded"})
    if (headline.find(word) != std::string::npos)
      return true;
  return headline.rfind("Contact:", 0) == 0;
}

// Whether a study list read from the document leaves the open study's headline and warnings as they
// are. One without a result here takes both from the record, which another program may have solved.
inline bool keepsOwn(bool solvedHere, const std::string &headline) {
  return solvedHere || !headline.empty();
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

// Adds what the reports on bolts and welds say when they are not a plain pass: the verdict, then
// the reasons. A reopened study has no joint tables, so its safety factor alone would read as a pass.
inline void addJoints(std::vector<std::string> &list, const nlohmann::json &reports) {
  const auto add = [&](const nlohmann::json &text) {
    if (text.is_string() && std::find(list.begin(), list.end(), text) == list.end())
      list.push_back(text.get<std::string>());
  };
  for (const char *kind : {"bolts", "welds"}) {
    const auto report = reports.is_object() ? reports.find(kind) : reports.end();
    if (report == reports.end() || !report->is_object())
      continue;
    if (report->value("verdict", nlohmann::json()) != "pass")
      add(report->value("headline", nlohmann::json()));
    const auto reasons = report->find("warnings");
    if (reasons != report->end() && reasons->is_array())
      for (const auto &reason : *reasons)
        add(reason);
  }
}

// The solver's notes saved in a record, without the ones that are among its warnings.
inline std::vector<std::string> notes(const nlohmann::json &record) {
  std::vector<std::string> out;
  const auto list = record.is_object() ? record.find("solver_notes") : record.end();
  if (list == record.end() || !list->is_array())
    return out;
  const auto said = warnings(record);
  for (const auto &item : *list)
    if (item.is_string() && std::find(said.begin(), said.end(), item) == said.end())
      out.push_back(item.get<std::string>());
  return out;
}

// Whether a flow solver's note limits what its numbers can be used for. The texts are
// accuracy_notes() and the volume check in services/sim/foam_post.py.
inline bool caution(const std::string &note) {
  for (const char *words : {"Unchecked", "likely too high", "reads high", "less reliable", "too coarse"})
    if (note.find(words) != std::string::npos)
      return true;
  return false;
}

// A flow result that is only a guide: its drag error was never checked, or the solver says so.
inline bool indicative(const std::string &dragError, const std::vector<std::string> &warnings,
                       const std::vector<std::string> &notes) {
  return dragError.rfind("Unchecked", 0) == 0 || !warnings.empty() ||
         std::any_of(notes.begin(), notes.end(), caution);
}

inline void setWarnings(nlohmann::json &record, const std::string &headline,
                        const std::vector<std::string> &warnings,
                        const std::vector<std::string> &notes = {}) {
  const auto set = [&](const char *key, const std::vector<std::string> &list) {
    if (list.empty() || noResult(headline))
      record.erase(key);
    else
      record[key] = list;
  };
  set("warnings", warnings);
  set("solver_notes", notes);
}

} // namespace ui::savedresult
