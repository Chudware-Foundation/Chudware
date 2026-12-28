// SimManager joints: the bolts and welds of a contact or fatigue study. A click on a hole or a seam asks the
// engine (doc_joint_at) for the joint that belongs there; the study keeps it as the engine's own
// study.bolts / study.welds entry (contracts/design_calc.md), so assistants and people edit the
// same records. Alike joints are shown and edited as one group.
#include "sim_manager_internal.h"
#include "loose_note.h"
#include "vibration_limits.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace ui {

namespace {

using json = nlohmann::json;
using Point = std::array<double, 3>;

constexpr std::size_t kMaxJoints = 200; // the engine's limit per study

bool readPoint(const json &row, const char *key, Point &out) {
  const auto it = row.is_object() ? row.find(key) : row.end();
  if (!row.is_object() || it == row.end() || !it->is_array() || it->size() != 3)
    return false;
  for (std::size_t k = 0; k < 3; ++k) {
    if (!(*it)[k].is_number())
      return false;
    out[k] = (*it)[k].get<double>();
  }
  return true;
}

double distance(const Point &a, const Point &b) {
  return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

std::vector<Point> weldPath(const json &weld) {
  std::vector<Point> out;
  if (weld.is_object() && weld.contains("path") && weld["path"].is_array())
    for (const auto &p : weld["path"]) {
      Point q{};
      const json row = {{"p", p}};
      if (readPoint(row, "p", q))
        out.push_back(q);
    }
  return out;
}

double weldLength(const json &weld) {
  const auto path = weldPath(weld);
  double length = 0.0;
  for (std::size_t i = 1; i < path.size(); ++i)
    length += distance(path[i - 1], path[i]);
  return length;
}

// The same place, whichever way round it was written.
bool sameJoint(const json &a, const json &b, bool bolt) {
  std::vector<Point> p, q;
  if (bolt) {
    p.resize(2);
    q.resize(2);
    if (!readPoint(a, "head", p[0]) || !readPoint(a, "nut", p[1]) || !readPoint(b, "head", q[0]) ||
        !readPoint(b, "nut", q[1]))
      return false;
  } else {
    p = weldPath(a);
    q = weldPath(b);
    if (p.size() != q.size() || p.empty())
      return false;
  }
  constexpr double kNear = 0.5; // mm
  const auto matches = [&](bool reversed) {
    for (std::size_t i = 0; i < p.size(); ++i)
      if (distance(p[i], q[reversed ? q.size() - 1 - i : i]) > kNear)
        return false;
    return true;
  };
  return matches(false) || matches(true);
}

// Entries that differ only in where they are.
std::vector<std::vector<std::size_t>> jointGroups(const json &list) {
  std::vector<std::vector<std::size_t>> out;
  std::vector<json> settings;
  for (std::size_t i = 0; i < list.size(); ++i) {
    json s = list[i];
    if (s.is_object())
      for (const char *key : {"head", "nut", "path", "name"})
        s.erase(key);
    const auto found = std::find(settings.begin(), settings.end(), s);
    if (found == settings.end()) {
      settings.push_back(std::move(s));
      out.push_back({i});
    } else {
      out[static_cast<std::size_t>(found - settings.begin())].push_back(i);
    }
  }
  return out;
}

double numberOf(const json &row, const char *key, double fallback) {
  double value = fallback;
  return finiteNumber(row, key, value) ? value : fallback;
}

std::string textOf(const json &row, const char *key, const char *fallback) {
  const auto it = row.is_object() ? row.find(key) : row.end();
  return row.is_object() && it != row.end() && it->is_string() ? it->get<std::string>() : fallback;
}

std::string counted(std::size_t n, const std::string &one) {
  return std::to_string(n) + " " + one + (n == 1 ? "" : "s");
}

kit::Tone verdictTone(const std::string &verdict) {
  return verdict == "fail"       ? kit::Tone::Err
         : verdict == "marginal" || verdict == "not_valid" ? kit::Tone::Warn
                                 : kit::Tone::Ok;
}

} // namespace

// ---------------------------------------------------------------- picking

bool SimManager::wantsJointPick(AppState &st) const {
  return (armedWell_ == kArmBolt || armedWell_ == kArmWeld) && wantsViewportFacePick(st);
}

void SimManager::pickJoint(AppState &st, const char *topo, uint32_t body, uint32_t topoId,
                           bool toggle) {
  if (!wantsJointPick(st))
    return;
  const Study &s = studies_[sel_];
  const bool bolt = armedWell_ == kArmBolt;
  json params = {{"doc_id", st.docMirror.docId()}, {"kind", bolt ? "bolt" : "weld"},
                 {"max_gap_mm", s.contactGapMm},   {"body_id", body},
                 {"topo", topo},                   {"topo_id", topoId}};
  st.rpc.call("doc_joint_at", std::move(params),
              [this, &st, studyId = s.id, bolt, toggle,
               lifetime = std::weak_ptr<int>(rpcLifetime_)](const core::RpcResult &r) {
                if (lifetime.expired())
                  return;
                const auto study = std::find_if(studies_.begin(), studies_.end(),
                                                [&](const Study &x) { return x.id == studyId; });
                if (study == studies_.end())
                  return;
                const char *list = bolt ? "bolts" : "welds";
                if (!r.result.is_object() || !r.result.contains(list) ||
                    !r.result[list].is_array() || r.result[list].empty()) {
                  std::string why = simJsonText(r.result, "error", "message", r.err.c_str());
                  st.toast(ui::ToastLevel::Warn,
                           why.empty() ? "The engine could not check this spot. Try again." : why);
                  return;
                }
                addJoints(st, *study, bolt, r.result, toggle);
              },
              30000);
}

void SimManager::addJoints(AppState &st, Study &s, bool bolt, const json &found, bool toggle) {
  json &list = bolt ? s.bolts : s.welds;
  const json &rows = found[bolt ? "bolts" : "welds"];
  const auto placed = [&](const json &row) {
    return std::find_if(list.begin(), list.end(),
                        [&](const json &have) { return sameJoint(have, row, bolt); });
  };
  // The first bolt is the clicked hole and the others match it; every weld is on the clicked spot.
  const bool taken = bolt ? placed(rows.front()) != list.end()
                          : std::all_of(rows.begin(), rows.end(), [&](const json &row) {
                              return placed(row) != list.end();
                            });
  if (taken) {
    if (!toggle)
      return;
    std::size_t removed = 0;
    for (const json &row : rows) {
      list.erase(placed(row));
      ++removed;
      if (bolt)
        break;
    }
    persist(st, s);
    st.toast(ui::ToastLevel::Info,
             "Removed " + counted(removed, bolt ? "bolt" : "weld") + ".");
    return;
  }
  if (bolt && !rows.front().contains("size")) {
    st.toast(ui::ToastLevel::Warn,
             "No standard bolt fits this " +
                 kit::fmtQuantity(numberOf(found, "hole_diameter_mm", 0.0), "mm") + " hole.");
    return;
  }
  std::size_t added = 0;
  for (json row : rows) {
    if (placed(row) != list.end())
      continue;
    if (list.size() >= kMaxJoints) {
      st.toast(ui::ToastLevel::Warn,
               "A study takes up to " + std::to_string(kMaxJoints) + (bolt ? " bolts." : " welds."));
      break;
    }
    // A second hole of the same size gets the same bolt, tightened the same way.
    if (bolt)
      for (auto it = list.rbegin(); it != list.rend(); ++it)
        if (textOf(*it, "size", "") == row["size"]) {
          for (const char *key : {"grade", "torque_nm", "nut_factor", "preload_n", "washers"})
            if (it->contains(key))
              row[key] = (*it)[key];
          break;
        }
    list.push_back(std::move(row));
    ++added;
  }
  if (added == 0)
    return;
  persist(st, s);
  const std::string what =
      bolt ? counted(added, rows.front()["size"].get<std::string>() + " bolt") : counted(added, "weld");
  st.toast(ui::ToastLevel::Info, "Added " + what + ". Click " +
                                     (bolt ? "a hole again to remove its bolt."
                                           : "the same place again to remove it."));
}

// ---------------------------------------------------------------- setup page

void SimManager::drawJointsForm(AppState &st, Study &s) {
  const UnitSys u = unitSys(st);
  const char *lenU = kit::unitText(u.len);
  bool changed = false;
  const bool contact = s.type == StudyType::Contact;
  (void)takeFocus("contact");
  if (vibrates(s.type) && s.bolts.empty())
    kit::dimText(s.welds.empty()
                     ? "Parts that touch count as glued together, which makes a bolted or welded joint too stiff. Click Bolt above, "
                       "then the hole, or Weld, then the line where the parts meet."
                     : "The parts are joined only along the welds. Weld every part that has to stay on.");
  if (s.type == StudyType::Fatigue && s.welds.empty())
    kit::dimText("Is the part welded? Click Weld above, then the line where two plates meet. A weld cracks long "
                 "before the metal around it, so the life is too long without it.");
  if (contact && s.bolts.empty() && s.welds.empty())
    kit::emptyState("study_contact", "No bolts or welds yet",
                    "Without them the parts only press on each other and can slide or lift off. "
                    "Click Bolt or Weld above, then a hole or the line where two parts meet.");

  // One card per group of alike joints. `set` writes a value to the whole group.
  const auto groupCards = [&](json &list, const char *id, const auto &title, const auto &body) {
    std::vector<std::size_t> remove;
    const auto groups = jointGroups(list);
    for (const auto &group : groups) {
      ImGui::PushID(static_cast<int>(group.front()));
      bool removed = false;
      if (kit::removableCard(id, title(list[group.front()], group.size()).c_str(), "study_contact",
                             nullptr, group.size() == 1 ? "Remove" : "Remove all of these",
                             &removed)) {
        kit::FieldGroup g(id, "Tightening torque");
        body(json(list[group.front()]), group, [&](const char *key, const json &value) {
          for (std::size_t i : group)
            if (value.is_null())
              list[i].erase(key);
            else
              list[i][key] = value;
          changed = true;
        });
      }
      kit::cardEnd();
      ImGui::PopID();
      if (removed)
        remove = group;
    }
    for (auto it = remove.rbegin(); it != remove.rend(); ++it)
      list.erase(*it);
    changed = changed || !remove.empty();
  };

  groupCards(
      s.bolts, "bolt",
      [](const json &b, std::size_t n) { return counted(n, textOf(b, "size", "?") + " bolt"); },
      [&](const json &b, const std::vector<std::size_t> &, const auto &set) {
        std::vector<std::string> sizes = {"M3",  "M4",  "M5",  "M6",  "M8",  "M10",
                                          "M12", "M16", "M20", "M24", "M30", "M36"};
        const std::string size = textOf(b, "size", "");
        const bool inch = !size.empty() && size[0] != 'M';
        auto at = std::find(sizes.begin(), sizes.end(), size);
        if (at == sizes.end())
          at = sizes.insert(sizes.end(), size);
        int pick = static_cast<int>(at - sizes.begin());
        if (kit::fieldCombo("size", "Size", &pick, sizes,
                            kit::FieldOpts().withTip("Thread size. The hole you clicked suggests "
                                                     "the first one.")))
          set("size", sizes[static_cast<std::size_t>(pick)]);

        std::vector<std::string> ids, labels;
        for (const auto &[grade, label] :
             inch ? std::vector<std::pair<const char *, const char *>>{
                        {"SAE2", "Grade 2 (low strength)"}, {"SAE5", "Grade 5 (standard)"},
                        {"SAE8", "Grade 8 (very strong)"}}
                  : std::vector<std::pair<const char *, const char *>>{
                        {"4.6", "4.6 (low strength)"}, {"5.8", "5.8"},
                        {"8.8", "8.8 (standard)"}, {"10.9", "10.9 (very strong)"},
                        {"12.9", "12.9 (strongest)"}, {"A2-70", "A2-70 stainless"},
                        {"A4-80", "A4-80 stainless (marine)"}}) {
          ids.push_back(grade);
          labels.push_back(label);
        }
        const std::string grade = textOf(b, "grade", inch ? "SAE5" : "8.8");
        auto g = std::find(ids.begin(), ids.end(), grade);
        if (g == ids.end()) {
          g = ids.insert(ids.end(), grade);
          labels.push_back(grade);
        }
        int strength = static_cast<int>(g - ids.begin());
        if (kit::fieldCombo("grade", "Strength", &strength, labels,
                            kit::FieldOpts().withTip("The number stamped on the bolt head.")))
          set("grade", ids[static_cast<std::size_t>(strength)]);

        if (b.contains("preload_n")) {
          bool has = true;
          double preload = numberOf(b, "preload_n", 0.0);
          if (kit::fieldNumber("preload", "Preload", &preload,
                               kit::FieldOpts()
                                   .withUnit(kit::unitText(u.force))
                                   .withScale(u.forceFromN)
                                   .withMin(1.0)
                                   .withPresent(&has)
                                   .withTip("Pull in each tightened bolt. Clear it to set a torque "
                                            "instead.")))
            set("preload_n", has ? json(preload) : json());
        } else {
          bool has = b.contains("torque_nm");
          double torque = numberOf(b, "torque_nm", 0.0);
          if (kit::fieldNumber("torque", "Tightening torque", &torque,
                               kit::FieldOpts()
                                   .withUnit("N\xc2\xb7m")
                                   .withMin(0.001)
                                   .withPresent(&has)
                                   .withHint("Recommended")
                                   .withTip("Leave empty to tighten to 75 % of what the bolt can "
                                            "take, the usual choice.")))
            set("torque_nm", has ? json(torque) : json());
        }
        const auto tapped = b.find("tapped");
        if (tapped != b.end() && tapped->is_boolean() && tapped->get<bool>()) {
          double depth = numberOf(b, "engagement_mm", 0.0);
          bool has = b.contains("engagement_mm");
          if (kit::fieldNumber("thread", "Thread depth", &depth,
                               kit::FieldOpts()
                                   .withUnit(lenU)
                                   .withScale(u.lenFromMm)
                                   .withMin(0.1)
                                   .withPresent(&has)
                                   .withHint("1.5 diameters")
                                   .withTip("How far the bolt screws into the last part.")))
            set("engagement_mm", has ? json(depth) : json());
        } else {
          kit::fieldReadout("nut", "Held by", "Nut");
        }
      });

  groupCards(
      s.welds, "weld",
      [](const json &w, std::size_t n) { return counted(n, textOf(w, "type", "fillet") + " weld"); },
      [&](const json &w, const std::vector<std::size_t> &group, const auto &set) {
        const bool butt = textOf(w, "type", "fillet") == "butt";
        const char *key = butt ? "depth_mm" : "leg_mm";
        double size = numberOf(w, key, 0.0);
        const auto length = [&](const char *tip) {
          return kit::FieldOpts().withUnit(lenU).withScale(u.lenFromMm).withMin(0.1).withTip(tip);
        };
        if (kit::fieldNumber("size", butt ? "Weld depth" : "Leg size", &size,
                             length(butt ? "How deep the weld goes. The part thickness for a full "
                                           "weld."
                                         : "Side of the weld's triangle along each part. About "
                                           "0.7 of the thinner part is usual.")))
          set(key, size);
        bool has = w.contains("thickness_mm");
        double thickness = numberOf(w, "thickness_mm", size);
        if (kit::fieldNumber("thickness", "Part thickness", &thickness,
                             length("Thickness of the thinner part. It sets how far the heat "
                                    "weakens the metal.")
                                 .withPresent(&has)
                                 .withHint("Same as the weld")))
          set("thickness_mm", has ? json(thickness) : json());
        static const char *const kProcess[3] = {"mig", "tig", "stick"};
        static const char *const kLabels[3] = {"MIG", "TIG", "Stick"};
        const std::string process = textOf(w, "process", "mig");
        int which = 0;
        for (int i = 0; i < 3; ++i)
          if (process == kProcess[i])
            which = i;
        if (kit::fieldEnum("process", "Process", &which, kLabels, 3,
                           kit::FieldOpts().withTip("TIG heats more metal beside the weld.")))
          set("process", kProcess[which]);
        double total = 0.0;
        for (std::size_t i : group)
          total += weldLength(s.welds[i]);
        kit::fieldReadout("length", "Total length",
                          kit::fmtQuantity(total * u.lenFromMm, lenU).c_str());
      });

  if (!contact && s.bolts.empty()) {
    if (changed)
      persist(st, s);
    return;
  }
  if (kit::cardBegin("contact", "Between the parts", studyTypeIcon(s.type))) {
    kit::FieldGroup g("ct", "Friction");
    if (contact) changed |= kit::fieldNumber(
        "gap", "Largest gap", &s.contactGapMm,
        kit::FieldOpts().withUnit(lenU).withScale(u.lenFromMm).withRange(0.001, 100.0).withTip(
            "Faces up to this far apart can touch under load. It must be a little more than the "
            "real clearance."));
    if (solvesFriction(studyToJson(s)))
      kit::fieldReadout("friction", "Friction", "Under Advanced parameters");
    else if (!s.bolts.empty())
      changed |= kit::fieldNumber(
          "friction", "Friction", &s.boltFriction,
          kit::FieldOpts().withRange(0.01, 1.0).withTip(
              "Grip between the bolted faces: 0.15 for clean machined metal, 0.1 if oily. It "
              "decides whether the joint slips."));
  }
  kit::cardEnd();
  if (changed)
    persist(st, s);
}

// ---------------------------------------------------------------- results

std::string SimManager::jointVerdict(const Study &s, const char *kind) {
  return s.advResult.is_object() && s.advResult.contains(kind)
             ? textOf(s.advResult[kind], "verdict", "")
             : std::string();
}

void SimManager::drawJointResults(AppState &st, const Study &s) {
  const UnitSys u = unitSys(st);
  const char *forceU = kit::unitText(u.force);
  const auto percent = [](double v) { return kit::fmtValue(100.0 * v, 3) + " %"; };
  const auto force = [&](double n) { return kit::fmtQuantity(n * u.forceFromN, forceU); };
  const auto stress = [&](double mpa) { return kit::fmtQuantity(mpa * u.stressFromMpa, kit::unitText(u.stress)); };
  const auto rowsOf = [](const json &report, const char *key) {
    return report.contains(key) && report[key].is_array() ? report[key] : json::array();
  };
  // The hardest-worked joints first; a long pattern shows only those.
  constexpr std::size_t kShown = 12;
  const auto table = [&](const char *id, json rows, const char *order,
                         const std::vector<const char *> &heads, const char *first,
                         const auto &cells) {
    std::stable_sort(rows.begin(), rows.end(), [&](const json &a, const json &b) {
      return numberOf(a, order, 0.0) > numberOf(b, order, 0.0);
    });
    std::vector<kit::MetricRow> out;
    std::vector<std::string> tips(std::min(rows.size(), kShown));
    for (std::size_t i = 0; i < tips.size(); ++i) {
      kit::MetricRow row;
      cells(rows[i], row, tips[i]);
      row.tooltip = tips[i].empty() ? nullptr : tips[i].c_str();
      out.push_back(std::move(row));
    }
    if (out.empty())
      return;
    kit::metricTable(id, heads, out, first);
    if (rows.size() > kShown)
      kit::dimText(("The " + std::to_string(kShown) + " hardest-worked of " +
                    std::to_string(rows.size()) + ".").c_str());
  };
  // Under the verdict: what lowered it, and what it does not cover.
  const auto caveats = [&](const json &report) {
    for (const auto &w : rowsOf(report, "warnings"))
      if (w.is_string())
        kit::inlineStatus(loosenote::sentence(w.get<std::string>()).c_str(), kit::Tone::Warn);
    std::string line;
    for (const auto &what : rowsOf(report, "not_checked"))
      if (what.is_string())
        line += (line.empty() ? "Not checked: " : ", ") + what.get<std::string>();
    if (!line.empty())
      kit::dimText((line + ".").c_str());
  };
  const auto assumptions = [&](const json &report) {
    for (const auto &a : rowsOf(report, "assumptions"))
      if (a.is_string())
        kit::dimText(loosenote::sentence(a.get<std::string>()).c_str());
  };

  // The bolts and the faces they clamp. `shaken`: at the worst moment of the shaking.
  const auto boltTables = [&](const json &report, bool shaken) {
    const json bolts = rowsOf(report, "bolts");
    const bool tires = shaken && !bolts.empty() && bolts.front().contains("life_s"); // one shock does not
    table("bolts", bolts, "proof_used", {tires ? "Lasts" : "Pull", "Strength used"}, "Bolt",
          [&](const json &b, kit::MetricRow &row, std::string &tip) {
            const double pulled = numberOf(b, "proof_used", 0.0), used = numberOf(b, "used_with_bending", pulled);
            row.metric = textOf(b, "name", "Bolt");
            row.values = {{force(numberOf(b, "bolt_force_n", 0.0))},
                          {percent(used), used > 1.0    ? kit::Tone::Err
                                          : used > 0.95 ? kit::Tone::Warn
                                                        : kit::Tone::Neutral}};
            if (double life = 0.0, lives = 0.0; tires && finiteNumber(b, "life_s", life)) {
              const bool sweeps = finiteNumber(b, "life_sweeps", life), timed = finiteNumber(b, "life_factor", lives);
              const bool endless = life >= vibration::kEndlessLife || numberOf(b, "endurance_fos", 15.0) >= 1.0;
              row.values[0] = {endless ? std::string("Endless") : sweeps ? vibration::countText(life) + " sweeps" : vibration::timeText(life),
                               endless || (timed && lives >= vibration::kLives) ? kit::Tone::Neutral
                               : timed && lives < 1.0                           ? kit::Tone::Err
                                                                                : kit::Tone::Warn};
              tip = "The stress in its thread swings by " + stress(numberOf(b, "swing_stress_mpa", 0.0)) + " each way. At the most it is pulled with " +
                    force(numberOf(b, "bolt_force_n", 0.0)) + ". ";
            }
            if (shaken)
              tip += "The shaking pulls " + force(numberOf(b, "added_by_shaking_n", 0.0)) +
                    " more and less on it. With what stays on the part it carries " +
                    force(numberOf(b, "side_force_n", 0.0)) + " sideways.";
            else
              tip = textOf(b, "size", "") + " " + textOf(b, "grade", "") + ", tightened to " +
                    force(numberOf(b, "preload_n", 0.0)) + ". The load adds " +
                    force(numberOf(b, "added_by_load_n", 0.0)) + " along the bolt and " +
                    force(numberOf(b, "side_force_n", 0.0)) + " sideways.";
            tip += " Its pull is " + percent(pulled) + " of the proof load";
            double bending = 0.0;
            tip += finiteNumber(b, "bending_stress_mpa", bending) ? ", and it bends with " + stress(bending) + "." : ".";
          });
    table("clamp", rowsOf(report, "clamped_faces"), "friction_needed_n",
          {"Clamp left", "Slip safety"}, "Clamped faces",
          [&](const json &f, kit::MetricRow &row, std::string &tip) {
            row.metric = "Pair " + kit::fmtValue(numberOf(f, "group", 0.0) + 1.0, 3);
            double kept = 0.0, slip = 0.0;
            const bool haveKept = finiteNumber(f, "clamp_kept", kept);
            const bool haveSlip = finiteNumber(f, "slip_safety_factor", slip);
            row.values = {{haveKept ? percent(kept) : "\xe2\x80\x94",
                           haveKept && kept < 0.05   ? kit::Tone::Err
                           : haveKept && kept < 0.25 ? kit::Tone::Warn
                                                     : kit::Tone::Neutral},
                          {haveSlip ? kit::fmtValue(slip, 3) : "No side load",
                           haveSlip && slip < 1.0   ? kit::Tone::Err
                           : haveSlip && slip < 1.5 ? kit::Tone::Warn
                                                    : kit::Tone::Neutral}};
            tip = "Pressed together with " + force(numberOf(f, shaken ? "clamp_left_n" : "clamp_in_service_n", 0.0)) +
                  (shaken ? " at the least. Friction can hold " : " under load. Friction can hold ") +
                  force(numberOf(f, "friction_available_n", 0.0)) + " and needs to hold " +
                  force(numberOf(f, "friction_needed_n", 0.0)) + ".";
          });
  };

  if (!jointVerdict(s, "bolts").empty()) {
    const json &report = s.advResult["bolts"];
    if (kit::cardBegin("bolt_results", "Bolts", "study_contact")) {
      const kit::Tone tone = verdictTone(textOf(report, "verdict", ""));
      if (vibrates(s.type))  // no reason for green: the shaking comes on top
        kit::inlineStatus(("Before any shaking: " + textOf(report, "headline", "")).c_str(),
                          tone == kit::Tone::Ok ? kit::Tone::Neutral : tone);
      else
        kit::inlineStatus(textOf(report, "headline", "").c_str(), tone);
      caveats(report);
      boltTables(report, false);
      assumptions(report);
      double pressed = 0.0, touching = 0.0;
      const json joint = s.advResult.value("joint", json());
      if (finiteNumber(joint, "pressed_area_mm2", pressed) && finiteNumber(joint, "touching_area_mm2", touching)) {
        const auto area = [&](double mm2) {
          return kit::fmtQuantity(mm2 * u.lenFromMm * u.lenFromMm, (std::string(kit::unitText(u.len)) + "\xc2\xb2").c_str(), 3);
        };
        kit::keyValueRow("Pressed together", (area(pressed) + " of " + area(touching)).c_str());
        kit::dimText(s.type == StudyType::Modal ? "The parts swing joined only there. A vibration study says whether shaking makes them slip or opens the joint."
                                                : "The parts swing joined only there.");
      }
    }
    kit::cardEnd();
  }
  if (s.type == StudyType::FreqResponse && s.advResult.is_object() && s.advResult.contains("shaking") && s.advResult["shaking"].is_object())
    for (const auto &[kind, title] : {std::pair{"sine", "Bolts in the steady vibration"}, {"random", "Bolts in the random vibration"}, {"shock", "Bolts in the shock"}}) {
      const auto [report, where] = vibration::worstAxis(s.advResult["shaking"], kind, "bolts");
      if (report.is_null())
        continue;
      if (kit::cardBegin((std::string("bolts_") + kind).c_str(), (title + where).c_str(), "study_contact")) {
        kit::inlineStatus(textOf(report, "headline", "").c_str(), verdictTone(textOf(report, "verdict", "")));
        boltTables(report, true);
      }
      kit::cardEnd();
    }
  const auto directionsCard = [&](const char *id, const std::string &title, const json &report) {
      if (kit::cardBegin(id, title.c_str(), "study_material")) {
        const std::string says = textOf(report, "headline", "");
        kit::inlineStatus(says.empty() ? "No strength was given, so it is not judged." : says.c_str(),
                          says.empty() ? kit::Tone::Warn : verdictTone(textOf(report, "verdict", "")));
        const json rows = rowsOf(report, "stresses");
        const bool oneBody = std::all_of(rows.begin(), rows.end(), [&](const json &one) { return textOf(one, "body", "") == textOf(rows[0], "body", ""); });
        table("directional", rows, "used", {"Stress", "Strength"}, "Direction",
              [&](const json &one, kit::MetricRow &row, std::string &tip) {
                tip = row.metric = textOf(one, "name", "");
                if (const std::string body = textOf(one, "body", "") + ", "; oneBody && row.metric.rfind(body, 0) == 0)
                  row.metric.erase(0, body.size()); // the narrow column cuts the end off, which tells the rows apart
                double strength = 0.0, used = 0.0;
                if (textOf(one, "direction", "") == "all" && finiteNumber(one, "used", used)) {
                  if (oneBody)
                    row.metric = "all together";
                  row.values = {{percent(used), used > 1.0 ? kit::Tone::Err : kit::Tone::Neutral}, {percent(1.0), kit::Tone::Neutral}};
                  return;
                }
                const bool known = finiteNumber(one, "strength_mpa", strength);
                const double here = numberOf(one, "stress_mpa", 0.0);
                row.values = {{stress(here), known && here > strength ? kit::Tone::Err : kit::Tone::Neutral},
                              {known ? stress(strength) : "\xe2\x80\x94", kit::Tone::Neutral}};
              });
        caveats(report);
      }
      kit::cardEnd();
  };
  if (isStaticFamily(s.type) && s.advResult.is_object() && s.advResult.contains("directional") && s.advResult["directional"].is_object())
    directionsCard("directional", "Cores, plies and facings", s.advResult["directional"]);
  if (s.type == StudyType::FreqResponse && s.advResult.is_object() && s.advResult.contains("shaking") && s.advResult["shaking"].is_object())
    for (const auto &[kind, title] : {std::pair{"sine", "Cores, plies and facings, steady vibration"}, {"random", "Cores, plies and facings, random vibration"}, {"shock", "Cores, plies and facings, shock"}})
      if (const auto [report, where] = vibration::worstAxis(s.advResult["shaking"], kind, "directional"); !report.is_null())
        directionsCard((std::string("directional_") + kind).c_str(), title + where, report);
  if (s.type == StudyType::FreqResponse && s.advResult.is_object() && s.advResult.contains("shaking") && s.advResult["shaking"].is_object())
    for (const auto &[kind, title] : {std::pair{"sine", "Welds in the steady vibration"}, {"random", "Welds in the random vibration"}, {"shock", "Welds in the shock"}}) {
      const auto [report, where] = vibration::worstAxis(s.advResult["shaking"], kind, "welds");
      if (report.is_null())
        continue;
      const bool shock = std::string_view(kind) == "shock";
      if (kit::cardBegin((std::string("welds_") + kind).c_str(), (title + where).c_str(), "study_contact")) {
        kit::inlineStatus(textOf(report, "headline", "").c_str(), verdictTone(textOf(report, "verdict", "")));
        table("shaken_welds", rowsOf(report, "welds"), "used", {"Weld used", shock ? "Metal beside it" : "Lasts"}, "Weld",
              [&](const json &w, kit::MetricRow &row, std::string &tip) {
                row.metric = textOf(w, "name", "Weld");
                double used = 0.0, base = 0.0, allowed = 0.0;
                const bool haveUsed = finiteNumber(w, "used", used);
                const bool haveBase = finiteNumber(w, "base_stress_mpa", base) && finiteNumber(w, "base_allowed_mpa", allowed) && allowed > 0.0;
                const kit::MetricCell first = {haveUsed ? percent(used) : "\xe2\x80\x94",
                                         used > 1.0 ? kit::Tone::Err : used > 0.9 ? kit::Tone::Warn : kit::Tone::Neutral};
                if (haveBase) tip = "The metal at the edge of the weld carries " + stress(base) + " of the " + stress(allowed) + " it is allowed. ";
                if (shock) {
                  row.values = {first, {haveBase ? percent(base / allowed) : "\xe2\x80\x94", haveBase && base > allowed ? kit::Tone::Err : kit::Tone::Neutral}};
                  return;
                }
                const json crack = w.value("crack", json::object());
                double endures = 0.0, life = 0.0;
                if (!finiteNumber(crack, "endurance_fos", endures)) {
                  row.values = {first, {"Not known", kit::Tone::Warn}};
                  tip += textOf(w, "note", "");
                  return;
                }
                const bool random = finiteNumber(crack, "life_s", life), sweeps = !random && finiteNumber(crack, "life_sweeps", life);
                double lives = 0.0;
                const bool timed = finiteNumber(crack, "life_factor", lives);
                const bool endless = random ? life >= vibration::kEndlessLife : endures >= 1.0 || (sweeps && life >= vibration::kEndlessLife);
                row.values = {first, {endless  ? std::string("Endless")
                                      : random ? vibration::timeText(life)
                                      : sweeps ? vibration::countText(life) + " sweeps"
                                               : kit::fmtValue(numberOf(crack, "cycles", 0.0), 2) + " cycles",
                                      endless || (timed && lives >= vibration::kLives) ? kit::Tone::Neutral
                                      : timed && lives < 1.0                           ? kit::Tone::Err
                                                                                       : kit::Tone::Warn}};
                tip += "It would crack " + textOf(crack, "where", "at the edge of the weld") + ", where the stress changes by " +
                       stress(numberOf(crack, "stress_range_mpa", 0.0)) + ".";
              });
        caveats(report);
      }
      kit::cardEnd();
    }

  // Under a repeated load each weld has a life of its own.
  if (s.type == StudyType::Fatigue && s.advResult.is_object() && s.advResult.contains("welds") &&
      s.advResult["welds"].is_object()) {
    const json &report = s.advResult["welds"];
    if (kit::cardBegin("weld_lives", "Welds", "study_contact")) {
      kit::inlineStatus(textOf(report, "headline", "").c_str(),
                        numberOf(report, "endurance_factor", 0.0) >= 1.0 ? kit::Tone::Ok : kit::Tone::Warn);
      caveats(report);
      json rows = rowsOf(report, "welds");
      for (json &row : rows)  // the shortest life first
        row["order"] = -numberOf(row, "cycles", 0.0);
      table("weld_lives", rows, "order", {"Stress range", "Life"}, "Weld",
            [&](const json &w, kit::MetricRow &row, std::string &tip) {
              row.metric = textOf(w, "name", "Weld");
              double range = 0.0, life = 0.0;
              if (!finiteNumber(w, "stress_range_mpa", range) || !finiteNumber(w, "cycles", life)) {
                row.values = {{"\xe2\x80\x94"}, {"Not known", kit::Tone::Warn}};
                tip = textOf(w, "note", "");
                return;
              }
              const auto stress = [&](double mpa) {
                return kit::fmtQuantity(mpa * u.stressFromMpa, kit::unitText(u.stress));
              };
              row.values = {{stress(range)},
                            {life >= 1e7 ? std::string("Over 10 million") : kit::fmtValue(life, 2) + " cycles"}};
              tip = "Cracks " + textOf(w, "crack", "at its edge") + ". Such a weld takes a range of " +
                    stress(numberOf(w, "fatigue_class_mpa", 0.0)) + " for 2 million cycles.";
            });
      assumptions(report);
    }
    kit::cardEnd();
  } else if (!jointVerdict(s, "welds").empty()) {
    const json &report = s.advResult["welds"];
    const char *stressU = kit::unitText(u.stress);
    if (kit::cardBegin("weld_results", "Welds", "study_contact")) {
      kit::inlineStatus(textOf(report, "headline", "").c_str(),
                        verdictTone(textOf(report, "verdict", "")));
      caveats(report);
      table("welds", rowsOf(report, "welds"), "used", {"Weld used", "Metal beside it"}, "Weld",
            [&](const json &w, kit::MetricRow &row, std::string &tip) {
              row.metric = textOf(w, "name", "Weld");
              double used = 0.0, beside = 0.0;
              const bool haveUsed = finiteNumber(w, "used", used);
              const bool haveBeside = finiteNumber(w, "beside_safety_factor", beside);
              row.values = {{haveUsed ? percent(used) : "\xe2\x80\x94",
                             used > 1.0   ? kit::Tone::Err
                             : used > 0.9 ? kit::Tone::Warn
                                          : kit::Tone::Neutral},
                            {haveBeside ? "FoS " + kit::fmtValue(beside, 3) : "\xe2\x80\x94",
                             haveBeside && beside < 1.0 ? kit::Tone::Err : kit::Tone::Neutral}};
              tip = "Heat lowers the yield strength from " +
                    kit::fmtQuantity(numberOf(w, "base_yield_mpa", 0.0) * u.stressFromMpa, stressU) +
                    " to " +
                    kit::fmtQuantity(numberOf(w, "haz_yield_mpa", 0.0) * u.stressFromMpa, stressU) +
                    " within " +
                    kit::fmtQuantity(numberOf(w, "haz_reach_mm", 0.0) * u.lenFromMm,
                                     kit::unitText(u.len)) +
                    " of the weld" +
                    (simJsonBool(w, "haz_is_estimate", false) ? " (an estimate for this metal). "
                                                              : ". ") +
                    textOf(w, "haz_basis", "");
            });
      assumptions(report);
    }
    kit::cardEnd();
  }

  if (s.advResult.is_object() && s.advResult.contains("contact") &&
      s.advResult["contact"].is_object()) {
    const json pairs = rowsOf(s.advResult["contact"], "pairs");
    const bool friction = std::any_of(pairs.begin(), pairs.end(),
                                      [](const json &p) { return p.contains("friction"); });
    if (!pairs.empty() && kit::cardBegin("contact_results", "Between the parts", "study_contact"))
      table("pairs", pairs, "contact_force_n",
            {"Pressed with", friction ? "Slip safety" : "Touching area"}, "Parts",
            [&](const json &p, kit::MetricRow &row, std::string &tip) {
              const json bodies = rowsOf(p, "bodies");
              row.metric = bodies.size() == 2 && bodies[0].is_number_integer() &&
                                   bodies[1].is_number_integer()
                               ? std::to_string(bodies[0].get<int>() + 1) + " and " +
                                     std::to_string(bodies[1].get<int>() + 1)
                               : "Pair";
              double areaMm2 = 0.0, pressure = 0.0;
              const bool haveArea = finiteNumber(p, "contact_area_mm2", areaMm2);
              const std::string area =
                  haveArea ? kit::fmtQuantity(areaMm2 * u.lenFromMm * u.lenFromMm,
                                              u.us ? "in\xc2\xb2" : "mm\xc2\xb2")
                           : "Not known";
              row.values = {{force(numberOf(p, "contact_force_n", 0.0))}, {area}};
              const json f = p.value("friction", json::object());
              const std::string state = textOf(f, "state", "open");
              if (friction && state == "open") {
                row.values[1] = {"Not touching"};
              } else if (friction) {
                double slip = 0.0, used = 0.0;
                const bool haveSlip = finiteNumber(f, "slip_safety_factor", slip);
                row.values[1] = {haveSlip                                 ? kit::fmtValue(slip, 3)
                                 : numberOf(f, "coefficient", 0.0) <= 0.0 ? "No friction"
                                 : finiteNumber(f, "used", used)          ? "No side load"
                                                                          : "Held by shape",
                                 haveSlip && slip <= 1.0  ? kit::Tone::Err
                                 : haveSlip && slip < 1.5 ? kit::Tone::Warn
                                                          : kit::Tone::Neutral};
                tip = "Touching area " + area + ", which " + state + ". Friction holds " +
                      force(numberOf(f, "force_n", 0.0)) + " sideways and can hold " +
                      force(numberOf(f, "limit_n", 0.0)) + ". ";
              }
              if (finiteNumber(p, "mean_contact_pressure_mpa", pressure))
                tip += "Average pressure " +
                       kit::fmtQuantity(pressure * u.pressFromMpa, kit::unitText(u.press)) + ".";
              else
                tip += "The parts touch at too few points of the mesh to give an area or a pressure.";
            });
    if (!pairs.empty())
      kit::cardEnd();
  }
}

// ---------------------------------------------------------------- viewport markers

void SimManager::collectWeldSegments(std::vector<float> &segs) const {
  if (sel_ < 0 || sel_ >= static_cast<int>(studies_.size()))
    return;
  const Study &s = studies_[sel_];
  const auto line = [&](const Point &a, const Point &b) {
    for (const Point &p : {a, b})
      for (double v : p)
        segs.push_back(static_cast<float>(v));
  };
  const auto step = [](const Point &p, const Point &d, double t) {
    return Point{p[0] + d[0] * t, p[1] + d[1] * t, p[2] + d[2] * t};
  };
  // Two directions square to `d`.
  const auto across = [](const Point &d, Point &a, Point &b) {
    const Point up = std::fabs(d[2]) < 0.9 ? Point{0, 0, 1} : Point{1, 0, 0};
    a = {d[1] * up[2] - d[2] * up[1], d[2] * up[0] - d[0] * up[2], d[0] * up[1] - d[1] * up[0]};
    const double n = std::hypot(a[0], a[1], a[2]);
    for (double &v : a)
      v /= n;
    b = {d[1] * a[2] - d[2] * a[1], d[2] * a[0] - d[0] * a[2], d[0] * a[1] - d[1] * a[0]};
  };
  const auto direction = [&](const Point &a, const Point &b, Point &d) {
    const double n = distance(a, b);
    if (!(n > 1e-6))
      return false;
    for (std::size_t k = 0; k < 3; ++k)
      d[k] = (b[k] - a[k]) / n;
    return true;
  };
  for (const json &weld : s.welds) {
    const auto path = weldPath(weld);
    const double size = numberOf(weld, "leg_mm", numberOf(weld, "depth_mm", 3.0));
    for (std::size_t i = 1; i < path.size(); ++i) {
      Point d{}, a{}, b{};
      if (!direction(path[i - 1], path[i], d))
        continue;
      across(d, a, b);
      line(path[i - 1], path[i]);
      // Short strokes across the line, as weld beads are drawn.
      const double length = distance(path[i - 1], path[i]);
      const int marks = std::clamp(static_cast<int>(length / std::max(size, 0.5)), 1, 200);
      for (int k = 0; k < marks; ++k) {
        const Point at = step(path[i - 1], d, length * (k + 0.5) / marks);
        for (const Point &side : {a, b})
          line(step(step(at, side, -0.7 * size), d, -0.3 * size),
               step(step(at, side, 0.7 * size), d, 0.3 * size));
      }
    }
  }
}

} // namespace ui
