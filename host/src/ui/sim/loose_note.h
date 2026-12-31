// Headline values that are not the part's own: those on loose elements of the mesh
// (core/sim/loose_elements.h), those at a sharp inner corner (core/sim/inner_corner.h) and those
// beside a sharp edge that a part presses on, and those where a bolt squeezes the part. The solver keeps such a value, marks it, and gives the same value for the rest of the part. Every
// place that shows one shows both. No GUI types: host/tests.
#pragma once

#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace ui::loosenote {

inline const nlohmann::json *child(const nlohmann::json *in, const std::string &key) {
  if (!in || !in->is_object())
    return nullptr;
  const auto it = in->find(key);
  return it == in->end() ? nullptr : &*it;
}

inline constexpr const char *kBlocks[] = {"loose_elements", "inner_corner", "contact_edges", "bolt_squeeze"};

// The block of `summary` that marks its value `key`, or nullptr.
inline const char *blockName(const nlohmann::json &summary, const std::string &key) {
  for (const char *name : kBlocks) {
    const nlohmann::json *list = child(child(&summary, name), "affected");
    if (list && list->is_array())
      for (const auto &item : *list)
        if (item.is_string() && item.get<std::string>() == key)
          return name;
  }
  return nullptr;
}

inline bool affected(const nlohmann::json &summary, const std::string &key) {
  return blockName(summary, key) != nullptr;
}

// Whether the value elsewhere settles the verdict. A tight bolt squeezes the metal under its head on purpose, and
// the bolt check judges that. Nothing vouches for the other marked places.
inline bool settled(const nlohmann::json &summary, const std::string &key) {
  const char *name = blockName(summary, key);
  return !name || (std::string(name) == "bolt_squeeze" && !child(child(&summary, name), "also_left_out"));
}

// Words for a marked value: where it lies, what the value elsewhere leaves out, and why.
struct Words {
  const char *where;
  std::string without;
  const char *why;
};
inline Words words(const nlohmann::json &summary, const std::string &key) {
  static constexpr struct {
    const char *where, *without, *why;
  } kWords[] = {{"on a loose element", "the loose elements of the mesh",
                 "The mesh has elements here that hang on the part by their corners only, so the value "
                 "there can be false. This is the value in the rest of the part."},
                {"at an inner corner", "the sharp inner corners",
                 "The exact stress at a sharp inner corner has no limit, so the value there rises with "
                 "every finer mesh. This is the value in the rest of the part. Add the real radius to "
                 "the corner to judge the stress there."},
                {"beside a contact edge", "the sharp edges where parts touch",
                 "The exact stress at a sharp edge that a part presses on has no limit, so the value there "
                 "rises with every finer mesh. This is the value in the rest of the part. Give the edge "
                 "its real radius to judge the stress there."},
                {"under a bolt", "the squeeze of the bolts",
                 "The metal under a tight bolt may yield a little, because the metal around holds it in. The "
                 "pressure under the head has its own limit in the bolt check. This is the value without that "
                 "pressure. The stress from the loads counts there too."}};
  const auto at = [](const std::string &name) {
    for (std::size_t i = 0; i < std::size(kBlocks); ++i)
      if (name == kBlocks[i])
        return i;
    return std::size_t{0};
  };
  const char *name = blockName(summary, key);
  const auto &own = kWords[name ? at(name) : 0];
  Words out{own.where, own.without, own.why};
  // The value elsewhere leaves out every marked place, so name those that hold more.
  const nlohmann::json *also = name ? child(child(&summary, name), "also_left_out") : nullptr;
  if (also && also->is_array())
    for (const auto &other : *also)
      if (other.is_string())
        out.without += std::string(" and ") + kWords[at(other.get<std::string>())].without;
  return out;
}

// The same value over the rest of the part.
inline std::optional<double> elsewhere(const nlohmann::json &summary, const std::string &key) {
  const char *name = blockName(summary, key);
  const nlohmann::json *value =
      name ? child(child(child(&summary, name), "elsewhere"), key) : nullptr;
  if (!value || !value->is_number() || !std::isfinite(value->get<double>()))
    return {};
  return value->get<double>();
}

// The equivalent alternating stress of a fatigue theory over the rest of the part.
inline std::optional<double> fatigueElsewhere(const nlohmann::json &summary, const char *theory) {
  for (const char *name : kBlocks) {
    const nlohmann::json *value =
        child(child(child(child(child(&summary, name), "elsewhere"), "theories"), theory), "sa_eq_mpa");
    if (value && value->is_number())
      return value->get<double>();
  }
  return {};
}

// How far the highest stress of a fatigue cycle stays below the yield strength, over the rest of the
// part when the peak is marked. Below 1 the part yields on the first load and has no fatigue life.
inline std::optional<double> yieldFos(const nlohmann::json &summary) {
  if (affected(summary, "yield_fos"))
    return elsewhere(summary, "yield_fos");
  const nlohmann::json *value = child(&summary, "yield_fos");
  return value && value->is_number() ? std::optional<double>(value->get<double>()) : std::nullopt;
}

// Why a result has no safety factor, life or verdict (core/sim/part_movement.h and
// loose_elements.h), empty when it has one.
inline std::string noSafetyFactor(const nlohmann::json &summary) {
  const nlohmann::json *fos = child(&summary, "min_fos");
  const nlohmann::json *note = child(&summary, "fos_note");
  return (!fos || fos->is_null()) && note && note->is_string() ? note->get<std::string>()
                                                               : std::string();
}

// Place (mm) of the marked value ("at_mm") or of the one elsewhere ("elsewhere_at_mm").
inline std::optional<std::array<double, 3>> place(const nlohmann::json &summary, const char *which,
                                                  const std::string &key) {
  const char *name = blockName(summary, key);
  const nlohmann::json *at = name ? child(child(child(&summary, name), which), key) : nullptr;
  if (!at || !at->is_array() || at->size() != 3)
    return {};
  std::array<double, 3> out{};
  for (std::size_t i = 0; i < 3; ++i) {
    if (!(*at)[i].is_number())
      return {};
    out[i] = (*at)[i].get<double>();
  }
  return out;
}

inline std::string placeText(const nlohmann::json &summary, const char *which,
                             const std::string &key) {
  const auto at = place(summary, which, key);
  if (!at)
    return {};
  char text[96];
  std::snprintf(text, sizeof text, "X %.4g  Y %.4g  Z %.4g mm", (*at)[0], (*at)[1], (*at)[2]);
  return text;
}

// The summary value that marks a plotted field, and what turns it into the field's own extreme:
// 0 when the summary leaves the fixture rings out of it, or takes another component.
struct FieldKey {
  const char *key = "";
  double factor = 0.0;
};
inline FieldKey fieldKey(const std::string &field) {
  static constexpr struct {
    const char *field;
    FieldKey key;
  } kFields[] = {{"von_mises", {"max_von_mises_raw_mpa", 1.0}},
                 {"displacement_mag", {"max_disp_mm", 1.0}},
                 {"disp_x", {"max_disp_mm", 0.0}},
                 {"disp_y", {"max_disp_mm", 0.0}},
                 {"disp_z", {"max_disp_mm", 0.0}},
                 {"fos", {"min_fos_raw", 1.0}},
                 {"fos_tresca", {"min_fos_tresca", 1.0}},
                 {"fos_rankine", {"min_fos_rankine", 1.0}},
                 {"tresca", {"max_tresca_mpa", 1.0}},
                 {"max_shear", {"max_tresca_mpa", 0.5}},
                 {"abs_principal", {"max_abs_principal_mpa", 1.0}},
                 {"p1", {"max_principal_mpa", 0.0}},
                 {"p3", {"min_principal_mpa", 0.0}},
                 {"temperature_peak", {"max_temp_c", 1.0}},
                 {"shaking_sine", {"max_von_mises_mpa", 1.0}}, // of that part of the "shaking" block
                 {"shaking_random", {"max_von_mises_mpa", 1.0}},
                 {"shaking_shock", {"max_von_mises_mpa", 1.0}}};
  for (const auto &entry : kFields)
    if (field == entry.field)
      return entry.key;
  return {};
}

// The value the legend gives for the rest of the part. The panel leaves the elements at the
// fixtures out of stress and safety factor, so the legend quotes the same number.
inline std::optional<double> legendElsewhere(const nlohmann::json &summary,
                                             const std::string &field) {
  const std::string key = field == "von_mises" ? "max_von_mises_mpa"
                          : field == "fos"     ? "min_fos"
                                               : fieldKey(field).key;
  if (affected(summary, key))
    return elsewhere(summary, key);
  const nlohmann::json *value = child(&summary, key);
  if (!value || !value->is_number())
    return {};
  return value->get<double>();
}

// An engine warning as people read it. "mesh_shape: the mesh ..." starts with a code for agents, and
// "(contact.interface_size_mm)" names an input that the text has just named in words. Other inputs get the
// labels that the app gives them.
inline std::string sentence(std::string text) {
  static constexpr const char *kName = "abcdefghijklmnopqrstuvwxyz_";
  const std::size_t code = text.find_first_not_of(kName);
  if (code != std::string::npos && code > 0 && text.compare(code, 2, ": ") == 0)
    text.erase(0, code + 2);
  for (std::size_t open = text.find(" ("); open != std::string::npos; open = text.find(" (", open + 1)) {
    const std::size_t close = text.find_first_not_of(std::string(kName) + ".", open + 2);
    if (close != std::string::npos && text[close] == ')' &&
        text.substr(open, close - open).find_first_of("._") != std::string::npos)
      text.erase(open, close + 1 - open);
  }
  static constexpr const char *kLabels[][2] = {
      {"contact.interface_size_mm", "Element size at contact"},
      {"interface_size_mm", "Element size at contact"},
      {"contact.max_gap_mm", "Largest gap"},
      {"max_gap_mm", "Largest gap"},
      {"contact.closed_fit", "Ignore small gaps"},
      {"closed_fit", "Ignore small gaps"},
      {"bond_gap_mm", "Join bodies across gaps up to"},
      {"head_pressure_limit_mpa limits that pressure", "Its own limit applies to that pressure"},
      {"the bolted_joint calculator checks", "the bolted joint calculator of the copilot checks"},
      {"mesh_size_mm", "Element size"},
      {"mesh_order 2 (tet10)", "quadratic elements"},
      {"summary.max_von_mises_raw_mpa", "Peak incl. fixtures"},
      {"reactions.moment_error_pct", "The error of the reaction moment in percent"}};
  for (const auto &[name, label] : kLabels)
    for (std::size_t at = text.find(name); at != std::string::npos; at = text.find(name, at + 1))
      text.replace(at, std::string(name).size(), label);
  if (!text.empty()) {
    text[0] = (char)std::toupper((unsigned char)text[0]);
    if (std::isalnum((unsigned char)text.back()) || text.back() == ')' || text.back() == '%')
      text += '.';
  }
  return text;
}

} // namespace ui::loosenote
