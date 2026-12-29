// SimManager viewport: the boundary conditions of the selected study, as signs on the faces they
// act on and as callouts that name them and give their values.
#include "sim_manager_internal.h"
#include "../../render/scalar_probe.h"
#include "../callout_layout.h"
#include "../feature_tree.h"
#include "../legend.h"
#include "../viewport_panel.h"
#include "pipe_sketch.h"
#include "sim_scene.h"
#include "vibration_limits.h"

#include <cfloat>

namespace ui {
namespace {

using json = nlohmann::json;
using P3 = std::array<float, 3>;
using render::BcKind;

const char *const kAxis[] = {"X", "Y", "Z"};

// The middle of the largest triangle: on the part, also when the part is hollow or L-shaped.
P3 onSurface(const render::DocMesh &mesh) {
  P3 out{};
  float largest = -1.0f;
  for (const auto &body : mesh.bodies)
    for (std::size_t t = 0; t + 2 < body.idx.size(); t += 3) {
      const auto at = [&](std::size_t k) {
        const std::size_t i = 3 * std::size_t(body.idx[t + k]);
        return Vec3{body.pos[i], body.pos[i + 1], body.pos[i + 2]};
      };
      const Vec3 a = at(0), b = at(1), c = at(2), n = cross(b - a, c - a);
      if (dot(n, n) <= largest) continue;
      largest = dot(n, n);
      out = {(a.x + b.x + c.x) / 3.0f, (a.y + b.y + c.y) / 3.0f, (a.z + b.z + c.z) / 3.0f};
    }
  return out;
}

std::optional<P3> point3(const json &owner, const char *key) {
  if (!owner.is_object() || !owner.contains(key) || !owner[key].is_array() || owner[key].size() != 3)
    return std::nullopt;
  P3 out{};
  for (std::size_t k = 0; k < 3; ++k) {
    if (!owner[key][k].is_number()) return std::nullopt;
    out[k] = owner[key][k].get<float>();
    if (!std::isfinite(out[k])) return std::nullopt;
  }
  return out;
}

float length3(const P3 &v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

// "-Z" for a world direction, else its parts.
std::string directionText(const P3 &v) {
  const float len = length3(v);
  if (!(len > 0.0f)) return {};
  for (int k = 0; k < 3; ++k)
    if (std::fabs(v[k]) > 0.99999f * len)
      return std::string(v[k] > 0 ? "+" : "-") + kAxis[k];
  std::string parts;
  for (int k = 0; k < 3; ++k)
    parts += (k ? ", " : "") + kit::fmtValue(v[k] / len, 2);
  return "along (" + parts + ")";
}

std::string axesText(const std::array<bool, 3> &on, bool wanted) {
  std::vector<std::string> names;
  for (int k = 0; k < 3; ++k)
    if (on[k] == wanted) names.push_back(kAxis[k]);
  std::string out;
  for (std::size_t i = 0; i < names.size(); ++i)
    out += (i == 0 ? "" : i + 1 == names.size() ? " and " : ", ") + names[i];
  return out;
}

std::array<bool, 3> heldAxes(const json &owner) {
  if (!owner.is_object() || !owner.contains("dofs") || !owner["dofs"].is_array())
    return {true, true, true};
  std::array<bool, 3> held{};
  for (const auto &axis : owner["dofs"])
    if (axis.is_number_integer() && axis.get<int>() >= 0 && axis.get<int>() < 3)
      held[axis.get<int>()] = true;
  return held;
}

// Name and sign of a support that holds `held`. `stiffness`, N/mm on each of its `faces`, is null for a rigid one.
void describeSupport(SimManager::Condition &c, const std::array<bool, 3> &held, const json &stiffness = json(), std::size_t faces = 1) {
  c.sign.held = held;
  const int count = held[0] + held[1] + held[2];
  c.sign.kind = count == 3 ? BcKind::Fixed : BcKind::Roller;
  c.title = count == 3 ? "Fixed support" : count == 1 ? "Roller support" : "Guided support";
  if (count == 0) {
    c.missing = "Holds no direction";
    return;
  }
  c.value = count == 3 ? "holds X, Y and Z"
                       : "holds " + axesText(held, true) + ", free in " + axesText(held, false);
  if (stiffness.is_null()) return;
  c.sign.kind = BcKind::Spring;
  c.title = "Elastic support";
  std::string each;
  for (std::size_t k = 0; k < 3; ++k) {
    const json &one = stiffness.is_array() && stiffness.size() == 3 ? stiffness[k] : stiffness;
    if (!one.is_number() || (!stiffness.is_array() && k > 0)) continue;
    if (held[k] || !stiffness.is_array()) each += (each.empty() ? "" : " / ") + kit::fmtValue(one.get<double>(), 4);
  }
  if (each.empty()) c.missing = "No stiffness set";
  c.value += (faces > 1 ? ", each gives way at " : ", gives way at ") + each + " N/mm";
}

json stiffnessOf(const json &selector) {
  return selector.is_object() ? selector.value("stiffness_n_mm", json()) : json();
}

std::uint64_t faceKeyOf(const json &selector) {
  if (!selector.is_object() || !selector.contains("_pick")) return 0;
  const auto &pick = selector["_pick"];
  if (!pick.is_object()) return 0;
  const std::uint64_t body = pick.value("body", 0u), topo = pick.value("topo", 0u);
  return body && topo ? body << 32 | topo : 0;
}

// Middle of the resolved points an agent-made face set carries.
std::optional<P3> middleOf(const json &faces) {
  double sum[3] = {};
  std::size_t n = 0;
  const std::function<void(const json &)> visit = [&](const json &set) {
    if (set.is_array()) {
      for (const auto &item : set) visit(item);
      return;
    }
    if (!set.is_object()) return;
    if (set.contains("facesets")) visit(set["facesets"]);
    if (!set.contains("points") || !set["points"].is_array()) return;
    for (const auto &p : set["points"])
      if (p.is_array() && p.size() == 3 && p[0].is_number() && p[1].is_number() && p[2].is_number()) {
        for (std::size_t k = 0; k < 3; ++k) sum[k] += p[k].get<double>();
        ++n;
      }
  };
  visit(faces);
  if (!n) return std::nullopt;
  return P3{float(sum[0] / n), float(sum[1] / n), float(sum[2] / n)};
}

const char *degC() { return kit::unitText(kit::Unit::DegC); }

bool boundsOf(const render::DocMesh &mesh, float lo[3], float hi[3]) {
  for (int k = 0; k < 3; ++k) {
    lo[k] = FLT_MAX;
    hi[k] = -FLT_MAX;
  }
  for (const auto &body : mesh.bodies) {
    if (body.pos.empty()) continue;
    const float a[3] = {body.bbMin.x, body.bbMin.y, body.bbMin.z};
    const float b[3] = {body.bbMax.x, body.bbMax.y, body.bbMax.z};
    for (int k = 0; k < 3; ++k) {
      lo[k] = std::min(lo[k], a[k]);
      hi[k] = std::max(hi[k], b[k]);
    }
  }
  return lo[0] <= hi[0];
}

} // namespace

const float *SimManager::conditionColor(render::BcFamily family) {
  using F = render::BcFamily;
  switch (family) {
  case F::Support: return palette.simGlyph;
  case F::Load: return palette.simArrow;
  case F::Temperature: return palette.simTemperature;
  case F::Heat: return palette.simHeat;
  case F::Convection: return palette.simConvection;
  case F::Joint: return palette.simJoint;
  case F::In: return palette.flowArrow;
  case F::Out: return palette.flowOutlet;
  case F::Preserve: return palette.simJoint;
  default: return palette.flowDomain;
  }
}

std::shared_ptr<const render::DocMesh> SimManager::glyphMesh(AppState &st) const {
  std::shared_ptr<render::DocMesh> mesh = st.docMeshAnalysisOwner.lock();
  if (!mesh) { // a result is shown: the part it belongs to waits in the document's session
    const auto *session = st.activeSession();
    if (session) mesh = session->cachedDocMesh;
  }
  if (!mesh || glyphMesh_.lock() != mesh) {
    glyphPoints_.clear();
    touching_.clear();
    pointShift_.clear();
  }
  glyphMesh_ = mesh;
  return mesh;
}

// The points a face's signs stand on, each with the surface normal THERE. Without the display
// triangles there is only the face's average, which is right for a flat face alone.
const render::FaceSamples &SimManager::facePoints(AppState &st, uint64_t key) const {
  const auto mesh = glyphMesh(st);
  const auto found = glyphPoints_.find(key);
  if (found != glyphPoints_.end()) return found->second;
  render::FaceSamples samples;
  if (mesh) samples = render::sampleFace(*mesh, uint32_t(key >> 32), uint32_t(key));
  const auto flat = st.faceNormalCache.find(key);
  if (samples.points.empty() && flat != st.faceNormalCache.end()) {
    const auto &f = flat->second;
    samples.points.push_back({{f[3], f[4], f[5]}, {f[0], f[1], f[2]}, FLT_MAX});
  }
  return glyphPoints_[key] = std::move(samples);
}

std::string SimManager::viewNote(AppState &st) const {
  if (st.leftPaneTab != AppState::LP_Simulation || !st.docMirror.hasDoc()) return {};
  if (emPanelOpen_)
    return "This study solves the waveguide entered in the panel, not the model in this view.";
  if (elPanelOpen_) return "This study solves the circuit, not the model in this view.";
  if (handoffPanelOpen_ && !(resultShown_ && !boardOverlay().empty()))
    return "This study solves the board, not the model in this view.";
  return {};
}

bool SimManager::conditionsShown(AppState &st) const {
  if (emPanelOpen_ || elPanelOpen_ || fwPanelOpen_ || handoffPanelOpen_) return false;
  if (!resultShown_) return previewActive(st);
  return showConditions_ && st.leftPaneTab == AppState::LP_Simulation &&
         !piping_.isOpen() && !hydraulic_.isOpen() && sel_ >= 0 && sel_ < (int)studies_.size() &&
         studies_[sel_].type != StudyType::Motion;
}

const Study *SimManager::heatSource(const Study &s, Study &made) const {
  if (s.heat == Study::Heat::FromStudy) {
    for (const Study &other : studies_)
      if (other.id == s.heatStudy && other.type == StudyType::ThermalFea) return &other;
    return nullptr;
  }
  if (s.heat != Study::Heat::Given) return nullptr;
  made.type = StudyType::ThermalFea;
  const auto each = [&](const char *key, auto &&use) {
    if (const auto rows = s.heatFaces.find(key); rows != s.heatFaces.end() && rows->is_array())
      for (const json &row : *rows)
        if (row.is_object()) use(row, row.value("face", json()));
  };
  for (const char *key : {"hot_faces", "cold_faces"})
    each(key, [&](const json &row, json face) {
      if (face.is_object() && row.contains("temperature")) face["temp_c"] = row["temperature"];
      made.fixtures.picks.push_back({std::move(face)});
    });
  each("loads", [&](const json &row, json face) {
    SimLoad load;
    double value = 0.0;
    load.faces.picks.push_back({std::move(face)});
    load.thermalKind = row.contains("h_w_m2k");
    if (finiteNumber(row, "h_w_m2k", value)) load.hWm2k = float(value);
    if (finiteNumber(row, "t_amb_c", value)) load.tAmbC = float(value);
    if (finiteNumber(row, "flux_w_m2", value)) load.fluxWm2 = float(value);
    made.loads.push_back(std::move(load));
  });
  return &made;
}

std::vector<SimManager::Condition> SimManager::collectConditions(AppState &st) const {
  if (sel_ < 0 || sel_ >= (int)studies_.size()) return {};
  return conditionsOf(st, studies_[sel_]);
}

std::vector<SimManager::Condition> SimManager::conditionsOf(AppState &st, const Study &s) const {
  std::vector<Condition> out;
  const UnitSys u = unitSys(st);
  const auto mesh = glyphMesh(st);
  const auto addPicks = [&](Condition &c, const std::vector<SimSel> &picks) {
    int gone = 0, unseen = 0;
    for (const SimSel &pick : picks) {
      if (pick.pickBody && pick.pickTopo) {
        c.faces.push_back(uint64_t(pick.pickBody) << 32 | pick.pickTopo);
        continue;
      }
      json clean = pick.selector;
      if (clean.is_object()) clean.erase("_pick");
      const auto asked = pickIds_.find(clean.dump());
      if (asked != pickIds_.end() && asked->second && asked->second->first)
        c.faces.push_back(uint64_t(asked->second->first) << 32 | asked->second->second);
      else if (asked != pickIds_.end() && asked->second) ++gone;
      else if (!pick.selector.is_object() ||
               pick.selector.value("kind", std::string()) != "face") ++unseen;
    }
    if (gone)
      c.missing = gone == 1 ? "A face no longer exists. Pick it again."
                            : std::to_string(gone) + " faces no longer exist. Pick them again.";
    else if (unseen && c.faces.empty())
      c.value += c.value.empty() ? "faces not shown" : " (faces not shown)";
  };
  const auto forceText = [&](const P3 &v) {
    return kit::fmtQuantity(length3(v) * u.forceFromN, kit::unitText(u.force)) + ", " +
           directionText(v);
  };
  const auto momentText = [&](const P3 &v) {
    return (u.us ? kit::fmtQuantity(length3(v) * 0.00885074579, "lbf\xc2\xb7in")
                 : kit::fmtQuantity(length3(v), "N\xc2\xb7mm")) + " about " + directionText(v);
  };
  const auto pressureText = [&](double mpa) {
    return kit::fmtQuantity(std::fabs(mpa) * u.pressFromMpa, kit::unitText(u.press)) +
           (mpa < 0 ? " pulling" : "");
  };

  if (s.type == StudyType::Topology) {
    const auto entryOf = [&](const std::string &faces) -> const json * {
      const json::json_pointer at(entryPointer(faces));
      return s.topo.contains(at) && s.topo[at].is_object() ? &s.topo[at] : nullptr;
    };
    std::map<std::string, int> count;
    const auto numbered = [&](const std::string &name) {
      return name + " " + std::to_string(++count[name]);
    };
    // A support saved without its own entry (static-study syntax) holds everything.
    if (s.topo.contains("fixtures") && s.topo["fixtures"].is_array()) {
      Condition bare;
      describeSupport(bare, {true, true, true});
      bare.node = SimNode::Boundaries;
      for (const auto &fixture : s.topo["fixtures"])
        if (fixture.is_object() && !fixture.contains("faces"))
          if (const auto key = faceKeyOf(fixture)) bare.faces.push_back(key);
      if (!bare.faces.empty()) out.push_back(std::move(bare));
    }
    for (const auto &well : topology::listWells(s.topo)) {
      if (!well.active || well.pointer.empty()) continue;
      Condition c;
      c.pointer = well.pointer;
      c.node = SimNode::Boundaries;
      c.selected = topoBcView_.armedPointer == well.pointer ||
                   (node_ == SimNode::Boundaries || node_ == SimNode::Regions
                        ? calloutPointer_ == well.pointer : false);
      const std::string token = topologyToolAt(s.topo, well.pointer);
      const json *entry = entryOf(well.pointer);
      const json &e = entry ? *entry : json::object();
      const auto number = [&](const char *key, double &value) { return finiteNumber(e, key, value); };
      double value = 0.0, second = 0.0;
      if (well.pointer == "/build_plate/faces") {
        c.sign.kind = BcKind::Preserve;
        c.title = "Build plate";
        c.node = SimNode::Regions;
      } else if (token == "fixture") {
        describeSupport(c, heldAxes(e));
      } else if (token == "force" || token.empty()) {
        c.sign.kind = BcKind::Force;
        c.title = numbered("Force");
        const auto v = e.contains("vec") ? point3(e, "vec") : point3(e, "vector");
        if (v && length3(*v) > 0.0f) {
          c.sign.vec = *v;
          c.value = forceText(*v);
        } else c.missing = "No force set";
      } else if (token == "pressure") {
        c.sign.kind = BcKind::Pressure;
        c.title = numbered("Pressure");
        if (number("magnitude", value) && value != 0.0) {
          c.sign.outward = value < 0.0;
          c.value = pressureText(value);
        } else c.missing = "No pressure set";
      } else if (token == "temperature") {
        c.sign.kind = BcKind::Temperature;
        c.title = "Fixed temperature";
        if (number("temperature_c", value)) c.value = kit::fmtQuantity(value, degC());
        else c.missing = "No temperature set";
      } else if (token == "flux" || token == "power") {
        const bool power = token == "power";
        c.sign.kind = power ? BcKind::HeatPower : BcKind::HeatFlux;
        c.title = numbered(power ? "Heat power" : "Heat flux");
        if (number(power ? "power_w" : "magnitude_w_m2", value) && value != 0.0) {
          c.sign.outward = value < 0.0;
          c.value = kit::fmtQuantity(std::fabs(value),
                                     kit::unitText(power ? kit::Unit::W : kit::Unit::W_m2)) +
                    (value < 0.0 ? " out" : " in");
        } else c.missing = power ? "No power set" : "No heat flux set";
      } else if (token == "convection") {
        c.sign.kind = BcKind::Convection;
        c.title = numbered("Convection");
        if (number("h_w_m2k", value) && value > 0.0 && number("ambient_c", second))
          c.value = kit::fmtQuantity(value, kit::unitText(kit::Unit::W_m2K)) + " to " +
                    kit::fmtQuantity(second, degC());
        else c.missing = "Film coefficient or ambient not set";
      } else if (token == "inlet") {
        c.sign.kind = BcKind::Inlet;
        c.title = numbered("Inlet");
        const auto v = point3(e, "velocity_m_s");
        if (v && length3(*v) > 0.0f) {
          c.sign.vec = *v;
          c.value = kit::fmtQuantity(length3(*v), kit::unitText(kit::Unit::m_s)) + ", " +
                    directionText(*v);
        } else c.missing = "No velocity set";
      } else if (token == "outlet") {
        c.sign.kind = BcKind::Outlet;
        c.title = numbered("Outlet");
        if (number("pressure_pa", value)) c.value = kit::fmtQuantity(value, kit::unitText(kit::Unit::Pa));
        else c.missing = "No pressure set";
      } else if (token == "wall") {
        c.sign.kind = BcKind::Wall;
        c.title = "Wall";
        c.value = "no flow through";
      } else {
        const bool keep = token == "preserve";
        c.sign.kind = keep ? BcKind::Preserve : BcKind::Exclude;
        c.title = keep ? "Keep material" : "Keep empty";
        c.node = SimNode::Regions;
      }
      if (well.pointer.rfind("/load_cases/", 0) == 0) {
        const auto cut = well.pointer.find('/', 12);
        const json::json_pointer at(well.pointer.substr(0, cut));
        const std::string name = s.topo[at].is_object() ? s.topo[at].value("name", std::string()) : "";
        c.title += " (" + (name.empty() ? "case " + std::to_string(std::stoi(at.back()) + 1) : name) + ")";
      }
      const json &faces = s.topo[json::json_pointer(well.pointer)];
      for (const auto &face : faces)
        if (const auto key = faceKeyOf(face)) c.faces.push_back(key);
      // A preserved region may be a box instead of faces.
      const bool boxed = e.contains("box_min_mm");
      if (faces.empty() && boxed) continue;
      if (faces.empty()) c.missing = "No faces picked";
      else if (c.faces.empty()) c.value += c.value.empty() ? "faces not shown" : " (faces not shown)";
      out.push_back(std::move(c));
    }
    return out;
  }

  if (s.type == StudyType::Motion) {
    // What moves and how far, and what stays where it is, at the middle of the parts.
    if (!mesh) return out;
    std::map<std::string, P3> middle;
    for (const auto &body : mesh->bodies) {
      const json *component = featureTreeAssemblyComponent(st.docMirror.tree(), body.body_id);
      if (!component || body.pos.empty()) continue;
      const std::string id = component->value("id", std::string());
      const P3 at{0.5f * (body.bbMin.x + body.bbMax.x), 0.5f * (body.bbMin.y + body.bbMax.y),
                  0.5f * (body.bbMin.z + body.bbMax.z)};
      middle[id] = at;
      if (!component->value("fixed", false)) continue;
      Condition c;
      c.sign.kind = BcKind::Fixed;
      c.title = component->value("name", id);
      c.value = "fixed in place";
      c.point = at;
      out.push_back(std::move(c));
    }
    const auto joints = motionJoints(st.docMirror.tree());
    for (std::size_t i = 0; i < s.motionDrivers.size(); ++i) {
      const MotionDriver &driver = s.motionDrivers[i];
      const auto joint = std::find_if(joints.begin(), joints.end(),
                                      [&](const MotionJoint &j) { return j.id == driver.mateId; });
      if (joint == joints.end()) continue;  // the setup step says so
      const auto second = middle.find(joint->components[1]), first = middle.find(joint->components[0]);
      Condition c;
      c.sign.kind = BcKind::Shake;
      c.title = "Driver " + std::to_string(i + 1);
      c.value = (joint->type == "angle" ? "turns " : "moves ") +
                sim::fmtU(driver.start, joint->unit.c_str(), u.us) + " to " +
                sim::fmtU(driver.stop, joint->unit.c_str(), u.us);
      if (second != middle.end()) c.point = second->second;
      else if (first != middle.end()) c.point = first->second;
      else continue;
      out.push_back(std::move(c));
    }
    return out;
  }

  if (isFlowFamily(s.type)) {
    std::vector<float> arrows, inlet, outlet, heads;
    collectFlowSetup(st, arrows, inlet, outlet, &heads);
    // The highest corner of a plane outline carries its callout.
    const auto top = [](const std::vector<float> &segs) -> std::optional<P3> {
      if (segs.size() < 3) return std::nullopt;
      P3 best{segs[0], segs[1], segs[2]};
      for (std::size_t i = 3; i + 2 < segs.size(); i += 3)
        if (segs[i + 2] > best[2]) best = {segs[i], segs[i + 1], segs[i + 2]};
      return best;
    };
    const bool heat = s.type == StudyType::Thermal || (s.flowSolver == 1 && s.flowThermal);
    const bool open = node_ == SimNode::Boundaries;
    float dir[3];
    flowIncomingDir(s, dir);
    Condition in;
    in.sign.kind = BcKind::Inlet;
    in.title = "Flow in";
    in.node = SimNode::Boundaries;
    in.selected = open;
    in.point = top(inlet);
    if (std::isfinite(s.flowSpeed) && s.flowSpeed > 0.0f)
      in.value = kit::fmtQuantity(s.flowSpeed, kit::unitText(kit::Unit::m_s)) + ", " +
                 directionText({dir[0], dir[1], dir[2]}) +
                 (heat ? ", " + kit::fmtQuantity(s.flowInletTempC, degC()) : std::string());
    else in.missing = "No flow speed set";
    Condition away;
    away.sign.kind = BcKind::Outlet;
    away.title = "Flow out";
    away.value = "open, at ambient pressure";
    away.node = SimNode::Boundaries;
    away.point = top(outlet);
    if (in.point) out.push_back(std::move(in));
    if (away.point) out.push_back(std::move(away));
    float lo[3], hi[3];
    if (heat && mesh && boundsOf(*mesh, lo, hi)) {
      Condition part;
      part.sign.kind = BcKind::HeatPower;
      part.node = SimNode::Boundaries;
      part.point = onSurface(*mesh);
      part.title = "Whole part";
      if (s.flowThermalType == 1)
        part.value = "makes " + kit::fmtQuantity(s.flowPowerW, kit::unitText(kit::Unit::W)) + " of heat inside";
      else if (s.flowWallMode == 0)
        part.value = "surface held at " + kit::fmtQuantity(s.flowWallTempC, degC());
      else if (s.flowWallMode == 1)
        part.value = kit::fmtQuantity(s.flowWallFluxWm2, kit::unitText(kit::Unit::W_m2)) + " from its surface";
      else
        part.value = "gives off " + kit::fmtQuantity(s.flowWallPowerW, kit::unitText(kit::Unit::W));
      out.push_back(std::move(part));
    }
    return out;
  }

  // ---- supports, one condition per setting
  const bool thermal = s.type == StudyType::ThermalFea;
  const std::size_t firstSupport = out.size();
  std::map<std::string, std::vector<SimSel>> supports;
  for (const SimSel &pick : s.fixtures.picks) {
    double temp = s.thermFixTempC;
    if (thermal) finiteNumber(pick.selector, "temp_c", temp);
    const auto held = heldAxes(pick.selector);
    supports[thermal ? std::to_string(temp)
                     : std::string{char('0' + held[0]), char('0' + held[1]), char('0' + held[2])} +
                           stiffnessOf(pick.selector).dump()]
        .push_back(pick);
  }
  for (const auto &group : supports) {
    Condition c;
    c.node = SimNode::Fixtures;
    c.selected = node_ == SimNode::Fixtures || armedWell_ == 0 || armedWell_ == kArmRoller;
    if (thermal) {
      double temp = s.thermFixTempC;
      finiteNumber(group.second.front().selector, "temp_c", temp);
      c.sign.kind = BcKind::Temperature;
      c.title = "Fixed temperature";
      if (std::isfinite(temp)) c.value = kit::fmtQuantity(temp, degC());
      else c.missing = "No temperature set";
    } else {
      const json &selector = group.second.front().selector;
      describeSupport(c, heldAxes(selector), stiffnessOf(selector), group.second.size());
    }
    addPicks(c, group.second);
    out.push_back(std::move(c));
  }

  // ---- loads
  double lmin = 1.0, lmax = 1.0;
  std::string cycle;
  if (s.type == StudyType::Fatigue) {
    float a = 0.0f, b = 0.0f;
    fatigueLoadFactors(s, a, b);
    lmin = a;
    lmax = b;
    if (lmin == -lmax) cycle = ", fully reversed";
    else cycle = ", cycling " + kit::fmtValue(lmin, 3) + " to " + kit::fmtValue(lmax, 3) + " times";
  }
  float maxForce = 0.0f, maxPressure = 0.0f;
  for (const SimLoad &load : s.loads) {
    if (load.mass) continue;
    if (load.pressure) maxPressure = std::max(maxPressure, std::fabs(load.pressureMpa));
    else maxForce = std::max(maxForce, length3({load.vec[0], load.vec[1], load.vec[2]}));
  }
  const bool loaded = takesWeight(s.type) || thermal;
  for (int i = 0; i < (int)s.loads.size(); ++i) {
    const SimLoad &load = s.loads[i];
    if (!loaded && !load.mass) continue;
    const std::string n = " " + std::to_string(i + 1);
    Condition c;
    c.node = SimNode::Load;
    c.load = i;
    c.selected = (node_ == SimNode::Load && loadIdx_ == i) || armedWell_ == i + 1;
    if (thermal && load.thermalKind == 1) {
      c.sign.kind = BcKind::Convection;
      c.title = "Convection" + n;
      if (load.hWm2k > 0.0f && std::isfinite(load.hWm2k) && std::isfinite(load.tAmbC))
        c.value = kit::fmtQuantity(load.hWm2k, kit::unitText(kit::Unit::W_m2K)) + " to " +
                  kit::fmtQuantity(load.tAmbC, degC());
      else c.missing = "Film coefficient not set";
    } else if (thermal) {
      c.sign.kind = BcKind::HeatFlux;
      c.title = "Heat flux" + n;
      c.sign.outward = load.fluxWm2 < 0.0f;
      if (std::isfinite(load.fluxWm2) && std::fabs(load.fluxWm2) > 1e-12f)
        c.value = kit::fmtQuantity(std::fabs(load.fluxWm2), kit::unitText(kit::Unit::W_m2)) +
                  (c.sign.outward ? " out" : " in") +
                  (load.definition.is_object() && load.definition.contains("schedule") &&
                           !load.definition["schedule"].is_null()
                       ? ", on a schedule" : "");
      else c.missing = "No heat flux set";
    } else if (load.mass) {
      c.sign.kind = BcKind::Mass;
      c.title = "Mass" + n;
      if (std::isfinite(load.massG) && load.massG > 0.0f)
        c.value = kit::fmtQuantity(load.massG, kit::unitText(kit::Unit::g));
      else c.missing = "No mass set";
      if (std::max({load.size[0], load.size[1], load.size[2]}) > 0.0f) {
        c.size = P3{load.size[0], load.size[1], load.size[2]};
        c.value += ", " + kit::fmtValue(load.size[0], 4) + " \xc3\x97 " + kit::fmtValue(load.size[1], 4) + " \xc3\x97 " +
                   kit::fmtValue(load.size[2], 4) + " mm";
      }
      if (load.placed) c.point = P3{load.at[0], load.at[1], load.at[2]};
      else if (load.faces.picks.size() == 1 && nativeFacesetLoad(load)) c.point = middleOf(load.faces.picks[0].selector);
    } else if (load.pressure) {
      c.sign.kind = BcKind::Pressure;
      c.title = "Pressure" + n;
      c.sign.outward = load.pressureMpa < 0.0f;
      c.sign.alternating = lmin * lmax < 0.0;
      c.strength = maxPressure > 0.0f ? std::fabs(load.pressureMpa) / maxPressure : 1.0f;
      if (std::isfinite(load.pressureMpa) && load.pressureMpa != 0.0f)
        c.value = pressureText(load.pressureMpa) + cycle;
      else c.missing = "No pressure set";
    } else {
      const P3 v{load.vec[0], load.vec[1], load.vec[2]};
      const float size = length3(v);
      c.sign.kind = BcKind::Force;
      c.sign.vec = v;
      c.title = "Force" + n;
      c.sign.alternating = lmin * lmax < 0.0;
      c.strength = maxForce > 0.0f ? size / maxForce : 1.0f;
      c.point = point3(load.definition, "at");
      if (const auto moment = point3(load.definition, "moment")) c.moment = *moment;
      const bool turns = length3(c.moment) > 0.0f;
      if (size > 0.0f) c.value = forceText(v);
      if (turns) {
        if (size > 0.0f) c.value += " and ";
        else {
          c.sign.kind = BcKind::Moment;
          c.sign.vec = c.moment;
          c.title = "Moment" + n;
        }
        c.value += momentText(c.moment);
      }
      if (!(size > 0.0f) && !turns) c.missing = std::isfinite(size) ? "No force set" : "Not a number";
      else c.value += cycle;
      if (c.point) c.value += ", acting off the face";
    }
    if (s.type == StudyType::FreqResponse && !load.mass && load.swings) {
      c.sign.alternating = true;
      if (!c.value.empty()) c.value += ", back and forth";
    }
    if (!nativeLoadHasFaces(load)) c.missing = "No faces picked";
    addPicks(c, load.faces.picks);
    out.push_back(std::move(c));
  }

  // ---- weight and rotation act on every bit of the part, so their signs stand just outside it
  float lo[3], hi[3];
  if (pullsItself(s) && mesh && boundsOf(*mesh, lo, hi)) {
    const P3 middle{0.5f * (lo[0] + hi[0]), 0.5f * (lo[1] + hi[1]), 0.5f * (lo[2] + hi[2])};
    const auto outside = [&](P3 from, const P3 &way, float gap) {
      const float size = length3(way), diagonal = std::hypot(hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]);
      float far_side = gap * diagonal;
      for (int k = 0; k < 3; ++k) far_side += std::fabs(way[k]) / size * 0.5f * (hi[k] - lo[k]);
      for (int k = 0; k < 3; ++k) from[k] += way[k] / size * far_side;
      return from;
    };
    if (s.pulled) {
      Condition c;
      c.node = SimNode::Load;
      c.sign.kind = BcKind::Force;
      c.sign.vec = {float(s.pullG[0]), float(s.pullG[1]), float(s.pullG[2])};
      const float size = length3(c.sign.vec);
      c.title = std::fabs(size - 1.0f) < 1e-4f ? "Own weight" : "Acceleration";
      c.value = kit::fmtQuantity(size, kit::unitText(kit::Unit::gAccel)) + ", pulls " + directionText(c.sign.vec) + cycle;
      c.point = outside(middle, {-c.sign.vec[0], -c.sign.vec[1], -c.sign.vec[2]}, 0.03f);
      out.push_back(std::move(c));
    }
    if (s.spins && takesRotation(s.type)) {
      Condition c;
      c.node = SimNode::Load;
      c.sign.kind = BcKind::Moment;
      c.sign.vec = c.moment = {float(s.spinAxis[0]), float(s.spinAxis[1]), float(s.spinAxis[2])};
      c.title = "Rotation";
      c.value = kit::fmtQuantity(s.spinRpm, "rpm") + " about " + directionText(c.moment);
      const float up[3] = {float(s.spinUp[0]), float(s.spinUp[1]), float(s.spinUp[2])};
      if (const float change = std::hypot(up[0], up[1], up[2]); change > 0.0f)
        c.value += ", changing by " + kit::fmtQuantity(change, "rad/s\xc2\xb2") + " about " + directionText({up[0], up[1], up[2]});
      c.value += cycle;
      // The point of the axis beside the middle of the part.
      float along = 0.0f, square = 0.0f;
      for (int k = 0; k < 3; ++k) {
        along += (middle[k] - float(s.spinAt[k])) * c.moment[k];
        square += c.moment[k] * c.moment[k];
      }
      P3 beside{};
      for (int k = 0; k < 3; ++k) beside[k] = float(s.spinAt[k]) + along / square * c.moment[k];
      // Farther out than the arrow of the weight, which can stand on the same line.
      const P3 a = outside(beside, c.moment, 0.27f),
               b = outside(beside, {-c.moment[0], -c.moment[1], -c.moment[2]}, 0.06f);
      c.outline = {a[0], a[1], a[2], b[0], b[1], b[2]};
      c.point = a;
      out.push_back(std::move(c));
    }
  }

  // ---- shaking comes in through the supports
  if (s.type == StudyType::FreqResponse) {
    Condition c;
    c.sign.kind = BcKind::Shake;
    c.title = "Base shaking";
    c.node = SimNode::Study;
    c.selected = node_ == SimNode::Study;
    const auto axes = vibration::axes(s.definition.is_object() ? s.definition.value("excitation_dir", json()) : json(), s.frDir);
    for (const auto &axis : axes) c.shakes.push_back({float(axis[0]), float(axis[1]), float(axis[2])});
    if (!axes.empty()) c.sign.vec = c.shakes[0];
    if (std::isfinite(s.frBaseG) && s.frBaseG > 0.0f)
      c.value = shakingText(s) + ", back and forth along " + vibration::axisNames(axes) + (axes.size() > 1 ? ", one after the other" : "");
    else c.missing = "No base input set";
    for (std::size_t i = firstSupport; i < out.size(); ++i)
      if (out[i].node == SimNode::Fixtures)
        c.faces.insert(c.faces.end(), out[i].faces.begin(), out[i].faces.end());
    if (!swingingCount(s)) out.push_back(std::move(c));
    const auto watched = s.definition.is_object() ? s.definition.value("response_at", json()) : json();
    for (std::size_t i = 0; watched.is_array() && i < watched.size(); ++i) {
      Condition sensor;
      sensor.point = point3({{"at", watched[i]}}, "at");
      if (!sensor.point) continue;
      sensor.sign.kind = BcKind::Sensor;
      sensor.title = "Accelerometer " + std::to_string(i + 1);
      sensor.node = SimNode::Study;
      out.push_back(std::move(sensor));
    }
  }

  if (heated(s) && mesh && boundsOf(*mesh, lo, hi)) {
    Condition c;
    c.node = SimNode::Load;
    c.sign.kind = BcKind::Temperature;
    c.point = onSurface(*mesh);
    c.title = "Heat";
    if (const char *issue = heatIssue(s)) c.missing = issue;
    else if (s.heat == Study::Heat::Uniform) c.value = "whole part at " + kit::fmtQuantity(s.heatC, degC());
    else {
      c.value = "temperatures of its heated and cooled faces";
      for (const Study &other : studies_)
        if (s.heat == Study::Heat::FromStudy && other.id == s.heatStudy) c.value = "temperatures of \"" + other.name + "\"";
    }
    if (c.missing.empty()) c.value += ", free of stress at " + kit::fmtQuantity(s.heatFreeC, degC());
    out.push_back(std::move(c));
    Study made;
    if (const Study *source = heatSource(s, made))
      for (Condition &face : conditionsOf(st, *source)) {
        face.node = SimNode::Load;
        face.load = -1;
        face.selected = false;
        out.push_back(std::move(face));
      }
  }

  // ---- what a study can carry beyond the pages: bolts, joints between bodies
  const auto list = [&](const char *key) -> json {
    return s.definition.is_object() && s.definition.contains(key) && s.definition[key].is_array()
               ? s.definition[key] : json::array();
  };
  if (isStaticFamily(s.type) || s.type == StudyType::Fatigue)
    for (const auto &bolt : takesJoints(s.type) ? s.bolts : list("bolts")) {
      Condition c;
      c.sign.kind = BcKind::Bolt;
      if (!bolt.is_object()) continue;
      const std::string name = bolt.value("name", std::string()), size = bolt.value("size", std::string());
      c.title = (name.empty() ? std::string("Bolt") : name) + (size.empty() ? "" : " " + size);
      c.point = point3(bolt, "head");
      c.end = point3(bolt, "nut");
      c.tapped = bolt.value("tapped", false);
      double number = 0.0;
      if (finiteNumber(bolt, "preload_n", number))
        c.value = kit::fmtQuantity(number * u.forceFromN, kit::unitText(u.force)) + " preload";
      else if (finiteNumber(bolt, "torque_nm", number))
        c.value = "tightened to " + kit::fmtQuantity(number, kit::unitText(kit::Unit::N_m));
      else c.value = "standard preload";
      c.diameter = size.size() > 1 && (size[0] == 'M' || size[0] == 'm')
                       ? std::strtof(size.c_str() + 1, nullptr) : 0.0f;
      if (!c.point || !c.end) c.missing = "Head or nut position not set";
      out.push_back(std::move(c));
    }
  const bool joins = isStaticFamily(s.type) || s.type == StudyType::Fatigue ||
                     s.type == StudyType::Modal || s.type == StudyType::FreqResponse;
  const std::size_t bodies = mesh ? mesh->bodies.size() : 0;
  if (joins && bodies >= 2 && bodies <= 24) {
    const json &d = s.definition;
    const bool hasContact = s.type == StudyType::Contact || (takesJoints(s.type) && !(s.bolts.empty() && s.welds.empty())) ||
                            (d.is_object() && d.contains("contact") && d["contact"].is_object() &&
                             d["contact"].value("enabled", json(true)) != json(false));
    const json rules = d.is_object() && d.contains("interfaces") && d["interfaces"].is_object()
                           ? d["interfaces"] : json();
    double glue = 0.0, gap = 0.0;
    finiteNumber(d, "bond_gap_mm", glue);
    if (hasContact) {
      gap = s.contactGapMm;  // 0.5 unless a contact study sets it
      if (s.type != StudyType::Contact && d.is_object() && d.contains("contact"))
        finiteNumber(d["contact"], "max_gap_mm", gap);
    }
    const float reach = float(std::max({glue, gap, 0.02}));
    const auto listed = [&](const char *key, std::size_t a, std::size_t b) {
      if (!rules.is_object() || !rules.contains(key) || !rules[key].is_array()) return false;
      for (const auto &pair : rules[key])
        if (pair.is_array() && pair.size() == 2 &&
            ((pair[0] == json(a + 1) && pair[1] == json(b + 1)) ||
             (pair[0] == json(b + 1) && pair[1] == json(a + 1))))
          return true;
      return false;
    };
    // A weld runs along the edge of the faces that touch.
    const auto welded = [&](const auto &patch) {
      for (const auto &weld : takesJoints(s.type) ? s.welds : list("welds")) {
        const json path = weld.is_object() ? weld.value("path", json()) : json();
        double size = 3.0;
        for (const char *key : {"leg_mm", "depth_mm"}) finiteNumber(weld, key, size);
        for (std::size_t i = 1; path.is_array() && i < path.size(); ++i) {
          const auto from = point3({{"at", path[i - 1]}}, "at"), to = point3({{"at", path[i]}}, "at");
          if (!from || !to) continue;
          for (const auto &at : patch.points) {
            double along = 0.0, length = 0.0, off = 0.0;
            for (int k = 0; k < 3; ++k) {
              along += (at.point[k] - (*from)[k]) * ((*to)[k] - (*from)[k]);
              length += ((*to)[k] - (*from)[k]) * ((*to)[k] - (*from)[k]);
            }
            const double t = length > 0.0 ? std::clamp(along / length, 0.0, 1.0) : 0.0;
            for (int k = 0; k < 3; ++k) {
              const double d = at.point[k] - (*from)[k] - t * ((*to)[k] - (*from)[k]);
              off += d * d;
            }
            if (off < 4.0 * size * size) return true;
          }
        }
      }
      return false;
    };
    for (std::size_t a = 0; a < bodies; ++a)
      for (std::size_t b = a + 1; b < bodies; ++b) {
        const auto ids = std::make_pair(mesh->bodies[a].body_id, mesh->bodies[b].body_id);
        auto found = touching_.find(ids);
        if (found == touching_.end())
          found = touching_.emplace(ids, render::touchingPoints(*mesh, ids.first, ids.second, reach)).first;
        if (found->second.points.empty()) continue;
        std::string mode = "joined";
        if (rules.is_object() || hasContact)
          mode = listed("bonded", a, b) ? "bonded" : listed("contact", a, b) ? "contact"
                 : rules.is_object() ? rules.value("default", std::string(hasContact ? "contact" : "free"))
                                     : "contact";
        else if (glue > 0.0) mode = "bonded";
        Condition c;
        c.patch = found->second;
        c.node = SimNode::Study;
        c.sign.kind = mode == "contact" ? BcKind::Contact : BcKind::Bond;
        c.title = "Body" + std::to_string(ids.first) + " and Body" + std::to_string(ids.second);
        c.value = mode == "contact" && welded(c.patch) ? "welded together"
                  : mode == "contact" && vibrates(s.type) ? s.bolts.empty() ? "not connected" : "joined where the bolts press them together"
                  : mode == "contact" ? "contact: push, but can separate"
                  : mode == "bonded" ? "bonded together"
                  : mode == "free"   ? "not connected"
                                     : "solved as one piece";
        if (mode == "free") {
          // Nothing passes between them, so no joint is drawn.
          c.point = c.patch.points.front().point;
          c.patch = {};
          c.sign.kind = BcKind::Wall;
        }
        out.push_back(std::move(c));
      }
  }
  return out;
}

const std::vector<SimManager::ConditionBatch> &SimManager::collectConditionBatches(AppState &st) {
  conditionBatches_.clear();
  conditions_ = collectConditions(st);
  if (conditions_.empty()) return conditionBatches_;
  const auto mesh = glyphMesh(st);
  float lo[3], hi[3], diagonal = 0.0f;
  if (mesh && boundsOf(*mesh, lo, hi))
    diagonal = std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                         (hi[2] - lo[2]) * (hi[2] - lo[2]));
  const float reach = 0.14f * (diagonal > 1e-3f ? diagonal : 100.0f);
  const bool setup = !resultShown_;
  // These draw their own scene or none: the callouts say the rest.
  const bool textOnly = isFlowFamily(studies_[sel_].type) || studies_[sel_].type == StudyType::Motion;

  // On a deformed result the signs move with the faces they stand on.
  if (st.renderer && pointShiftMesh_ != st.renderer->meshGeneration()) {
    pointShift_.clear();
    pointShiftMesh_ = st.renderer->meshGeneration();
  }
  const auto moved = [&](uint64_t key, render::FaceSamples face) {
    if (setup || !st.renderer || st.renderer->deformScale() == 0.0f) return face;
    auto found = pointShift_.find(key);
    if (found == pointShift_.end()) {
      std::vector<Renderer::Movement> shift;
      for (const auto &at : face.points) shift.push_back(st.renderer->movementNear(at.point));
      found = pointShift_.emplace(key, std::move(shift)).first;
    }
    for (std::size_t i = 0; i < face.points.size() && i < found->second.size(); ++i) {
      const auto shift = st.renderer->drawnShift(found->second[i]);
      for (int k = 0; k < 3; ++k) face.points[i].point[k] += shift[k];
    }
    return face;
  };

  // In a narrow hole the signs shrink and crowd until their green and orange read as stress and cover the real one. With a
  // result there, the callout alone points at the hole.
  const auto crowded = [&](BcKind kind, const render::FaceSamples &face) {
    return !setup && kind != BcKind::Force && !face.points.empty() &&
           std::all_of(face.points.begin(), face.points.end(), [&](const render::FaceSample &at) { return at.clearance < 1.2f * reach; });
  };

  const bool anySelected = std::any_of(conditions_.begin(), conditions_.end(),
                                       [](const Condition &c) { return c.selected; });
  for (Condition &c : conditions_) {
    const render::BcFamily family = render::bcFamily(c.sign.kind);
    const bool dimmed = setup && anySelected && !c.selected;
    auto batch = std::find_if(conditionBatches_.begin(), conditionBatches_.end(),
                              [&](const ConditionBatch &b) {
                                return b.family == family && b.selected == c.selected && b.dimmed == dimmed;
                              });
    if (batch == conditionBatches_.end()) {
      conditionBatches_.push_back({family, setup && c.selected, dimmed, {}, {}});
      batch = std::prev(conditionBatches_.end());
    }
    render::BcGeometry &g = batch->geometry;
    if (setup) batch->faces.insert(batch->faces.end(), c.faces.begin(), c.faces.end());
    g.segs.insert(g.segs.end(), c.outline.begin(), c.outline.end());

    // The faces it acts on, and their middle.
    std::vector<render::FaceSamples> faces;
    for (uint64_t key : c.faces) faces.push_back(moved(key, facePoints(st, key)));
    if (!c.patch.points.empty()) faces.push_back(c.patch);
    P3 middle{};
    std::size_t count = 0;
    for (const auto &face : faces)
      for (const auto &at : face.points) {
        for (int k = 0; k < 3; ++k) middle[k] += at.point[k];
        ++count;
      }
    for (float &k : middle) k /= float(std::max<std::size_t>(count, 1));

    const bool turning = length3(c.moment) > 0.0f;
    const bool remote = c.point && (c.sign.kind == BcKind::Force || c.sign.kind == BcKind::Moment ||
                                    c.sign.kind == BcKind::Mass);
    const bool empty = c.sign.kind == BcKind::Force && !(length3(c.sign.vec) > 0.0f);
    if (c.sign.kind == BcKind::Bolt) {
      if (c.point && c.end)
        render::appendBolt(g, *c.point, *c.end, c.diameter > 0.0f ? c.diameter : 0.15f * reach, c.tapped);
    } else if (c.sign.kind == BcKind::Sensor) {
      if (c.point) render::appendSensor(g, *c.point, 0.15f * reach);
    } else if (remote || c.sign.kind == BcKind::Mass || c.sign.kind == BcKind::Moment) {
      // It acts at one point; broken lines lead to the faces that carry it.
      const P3 at = c.point ? *c.point : middle;
      if (c.sign.kind == BcKind::Force && !empty)
        render::appendBcSign(g, c.sign, {at, {-c.sign.vec[0], -c.sign.vec[1], -c.sign.vec[2]}, FLT_MAX},
                             0.3f * reach, reach);
      if (c.sign.kind == BcKind::Mass) render::appendMass(g, at, 0.35f * reach, c.size);
      if (c.point)
        for (const auto &face : faces)
          for (std::size_t i = 0; i < face.points.size();
               i += std::max<std::size_t>(1, face.points.size() / 4))
            render::appendDashes(g, at, face.points[i].point, 0.12f * reach);
      c.marks.push_back({at, {0, 0, 0}, FLT_MAX});
    } else if (!textOnly && !empty) {
      for (const auto &face : faces)
        if (!crowded(c.sign.kind, face)) render::appendBcFace(g, c.sign, face, reach, c.strength);
      for (std::size_t i = 1; i < c.shakes.size(); ++i) {
        render::BcSign other = c.sign;
        other.vec = c.shakes[i];
        for (const auto &face : faces)
          if (!crowded(other.kind, face)) render::appendBcFace(g, other, face, reach, c.strength);
      }
    }
    if (turning && (count || c.point))
      render::appendMoment(g, c.point ? *c.point : middle, c.moment, 0.55f * reach);

    if (c.marks.empty() && c.point) c.marks.push_back({*c.point, {0, 0, 0}, FLT_MAX});
    if (c.marks.empty())
      for (const auto &face : faces)
        c.marks.insert(c.marks.end(), face.points.begin(), face.points.end());
  }
  return conditionBatches_;
}

bool SimManager::overCallout(const ImVec2 &mouse) const {
  if (calloutFrame_ < ImGui::GetFrameCount() - 1) return false;
  return std::any_of(callouts_.begin(), callouts_.end(), [&](const CalloutHit &hit) {
    return mouse.x >= hit.box[0] && mouse.y >= hit.box[1] && mouse.x < hit.box[2] && mouse.y < hit.box[3];
  });
}

void SimManager::drawConditionCallouts(AppState &st, const simscene::ViewportCtx &vp, ImDrawList *dl) {
  callouts_.clear();
  calloutFrame_ = ImGui::GetFrameCount();
  if (const std::string note = viewNote(st); !note.empty()) pipescene::drawHint(vp, dl, note.c_str());
  if (!conditionsShown(st)) return;
  Study &s = studies_[sel_];
  const bool setup = !resultShown_;
  ImVec2 lo = vp.imgMin, hi = vp.imgMax;
  ui::viewportClearRect(lo, hi);
  const float line = ImGui::GetTextLineHeight(), pad = metrics::px(5), bar = metrics::px(4);
  const float mark = line * 0.95f;  // room of the warning sign
  // The top row belongs to the view tools and the picking banner, the lower left to the axes.
  const LayoutBox bounds{lo.x + pad, lo.y + line * 3.4f, hi.x - pad, hi.y - pad};
  std::vector<LayoutBox> avoid;
  ImVec2 a, b;
  if (extreme_.box[2] > extreme_.box[0])
    avoid.push_back({extreme_.box[0] - pad, extreme_.box[1] - pad, extreme_.box[2] + pad, extreme_.box[3] + pad});
  if (ui::legendRect(a, b)) avoid.push_back({a.x - pad, a.y - pad, b.x + pad, b.y + pad});

  struct Text {
    std::string title, value;
    bool warn = false;
  };
  const auto sizeOf = [&](const Text &t) {
    const float w = ImGui::CalcTextSize(t.title.c_str()).x +
                    (t.value.empty() ? 0.0f : ImGui::CalcTextSize(t.value.c_str()).x + pad * 1.6f);
    return ImVec2(w + bar + pad * 2.4f + (t.warn ? mark : 0.0f), line + pad * 1.4f);
  };
  const ImU32 ink = Palette::toU32(palette.text), paper = Palette::toU32(palette.panelBg);
  const ImU32 warn = Palette::toU32(palette.statusWarn);
  const bool pointer = setup && vp.hovered && !vp.navigating;
  const ImVec2 mouse = ImGui::GetMousePos();
  const auto inside = [&](const LayoutBox &box) {
    return mouse.x >= box.x0 && mouse.y >= box.y0 && mouse.x < box.x1 && mouse.y < box.y1;
  };
  const auto drawBox = [&](const LayoutBox &box, const Text &t, const float *color, bool selected) {
    const bool hot = pointer && inside(box);
    const ImVec2 p0(box.x0, box.y0), p1(box.x1, box.y1);
    const float round = metrics::px(3);
    dl->AddRectFilled(p0, p1, paper, round);
    dl->AddRectFilled(p0, {box.x0 + bar, box.y1}, t.warn && !color ? warn : Palette::toU32(color), round,
                      ImDrawFlags_RoundCornersLeft);
    dl->AddRect(p0, p1, t.warn ? warn : selected || hot ? Palette::toU32(palette.accent)
                                                        : Palette::toU32(color),
                round, 0, metrics::stroke(selected ? 2.5f : t.warn || hot ? 1.8f : 1.0f));
    float x = box.x0 + bar + pad;
    const float y = box.y0 + pad * 0.7f;
    if (t.warn) { // a triangle with an exclamation mark: readable without its colour
      const float h = line * 0.8f, top = box.y0 + (box.y1 - box.y0 - h) * 0.5f, mid = x + h * 0.55f;
      dl->AddTriangle({mid, top}, {x, top + h}, {x + h * 1.1f, top + h}, warn, metrics::stroke(1.6f));
      dl->AddLine({mid, top + h * 0.36f}, {mid, top + h * 0.68f}, warn, metrics::stroke(1.6f));
      dl->AddCircleFilled({mid, top + h * 0.84f}, metrics::stroke(1.1f), warn);
      x += mark + pad * 0.4f;
    }
    dl->AddText({x, y}, ink, t.title.c_str());
    if (!t.value.empty())
      dl->AddText({x + ImGui::CalcTextSize(t.title.c_str()).x + pad * 1.6f, y},
                  t.warn ? ink : ImGui::GetColorU32(ImGuiCol_Text, 0.78f), t.value.c_str());
    return hot;
  };

  dl->PushClipRect(lo, hi, true);
  int hotCondition = -1, hotStep = -1;
  // What still stops a run, stacked in the lower left above the axes. The pane says the same.
  std::vector<SetupStep> steps;
  if (setup && !runUi().running) steps = setupSteps(st, s);
  float y = hi.y - line * 5.6f;
  for (int i = (int)steps.size() - 1; i >= 0; --i) {
    if (steps[i].status != 2 || steps[i].issue.empty()) continue;
    const Text t{steps[i].title ? steps[i].title : steps[i].label ? steps[i].label : "Setup",
                 steps[i].issue, true};
    const ImVec2 size = sizeOf(t);
    const LayoutBox box{lo.x + pad * 2.0f, y - size.y, lo.x + pad * 2.0f + size.x, y};
    if (box.y0 < bounds.y0 || box.x1 > bounds.x1) continue;
    if (drawBox(box, t, nullptr, false)) hotStep = i;
    callouts_.push_back({{box.x0, box.y0, box.x1, box.y1}, -1, i});
    avoid.push_back(box);
    y = box.y0 - pad;
  }

  // One callout per condition, led to the sign nearest the viewer.
  std::vector<Callout> places;
  std::vector<int> owner;
  std::vector<bool> behind;
  std::vector<Text> texts;
  std::vector<std::size_t> order(conditions_.size());
  for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](std::size_t x, std::size_t z) {
    return conditions_[x].selected > conditions_[z].selected;
  });
  const ImVec2 centre((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
  const auto model = glyphMesh(st);
  std::size_t corners = 0;
  if (model)
    for (const auto &body : model->bodies) corners += body.idx.size();
  // The model is in front of a point on it.
  const auto covered = [&](const ImVec2 &screen, const P3 &point) {
    if (!model || corners > 150000) return false;
    float o[3], d[3];
    simscene::screenRay(vp, screen, o, d);
    render::ScalarHit hit;
    for (const auto &body : model->bodies)
      render::probeTriangles(body.pos, body.idx, std::vector<float>(body.pos.size() / 3, 0.0f), {}, 0.0f,
                             {o[0], o[1], o[2]}, {d[0], d[1], d[2]}, [](Vec3) { return true; }, hit);
    if (!std::isfinite(hit.value)) return false;
    const float gap = (point[0] - hit.point.x) * d[0] + (point[1] - hit.point.y) * d[1] +
                      (point[2] - hit.point.z) * d[2];
    return gap > 4.0f * st.renderer->worldPerPixel(vp.vh);
  };
  for (std::size_t i : order) {
    const Condition &c = conditions_[i];
    if (c.marks.empty()) continue;
    // Signs on the near side of the part first; among those the one nearest their middle.
    ImVec2 mean(0, 0);
    struct Seen {
      ImVec2 first;
      bool second;
      P3 third;
    };
    std::vector<Seen> seen;
    bool anyNear = false;
    for (const auto &at : c.marks) {
      ImVec2 p;
      if (!simscene::worldToScreen(vp, at.point.data(), p)) continue;
      const float facing = at.normal[0] * vp.cam.dir.x + at.normal[1] * vp.cam.dir.y +
                           at.normal[2] * vp.cam.dir.z;
      seen.push_back({p, facing < -0.02f, at.point});
      anyNear = anyNear || facing >= -0.02f;
    }
    float n = 0.0f;
    for (const auto &p : seen)
      if (!anyNear || !p.second) {
        mean.x += p.first.x;
        mean.y += p.first.y;
        n += 1.0f;
      }
    if (n == 0.0f) continue;
    mean = ImVec2(mean.x / n, mean.y / n);
    const auto away = [&](const ImVec2 &p) {
      return (p.x - mean.x) * (p.x - mean.x) + (p.y - mean.y) * (p.y - mean.y);
    };
    std::vector<std::pair<ImVec2, P3>> usable;
    for (const auto &p : seen)
      if (!anyNear || !p.second) usable.push_back({p.first, p.third});
    std::sort(usable.begin(), usable.end(),
              [&](const auto &x, const auto &z) { return away(x.first) < away(z.first); });
    ImVec2 at = usable.front().first;
    // The wall of a hole can face the viewer behind the part. Point where it can be seen, if any
    // of a few tries can.
    bool open = !anyNear || c.marks.size() == 1; // a single point can lie inside the part
    const std::size_t step = std::max<std::size_t>(1, usable.size() / 8);
    for (std::size_t k = 0; !open && k < usable.size(); k += step)
      if (!covered(usable[k].first, usable[k].second)) {
        at = usable[k].first;
        open = true;
      }
    // Outside the view, such as a force that acts far from its face: named at the edge.
    at.x = std::clamp(at.x, lo.x + pad, hi.x - pad);
    at.y = std::clamp(at.y, bounds.y0, hi.y - pad);
    Text t{c.title, c.missing.empty() ? c.value : c.missing, !c.missing.empty()};
    const ImVec2 size = sizeOf(t);
    Callout place;
    place.x = at.x;
    place.y = at.y;
    place.dirX = at.x - centre.x;
    place.dirY = at.y - centre.y;
    place.width = size.x;
    place.height = size.y;
    places.push_back(place);
    owner.push_back((int)i);
    // The deformed part is not the one tested, so only a setup says "hidden".
    behind.push_back(!anyNear || (setup && !open));
    texts.push_back(std::move(t));
  }
  placeCallouts(places, bounds, avoid, line * 3.2f, pad);
  for (std::size_t i = 0; i < places.size(); ++i) {
    if (!places[i].placed) continue;
    const Callout &p = places[i];
    const Condition &c = conditions_[owner[i]];
    const float *color = conditionColor(render::bcFamily(c.sign.kind));
    // To the nearest edge of the box, not through its text.
    const ImVec2 at(p.x, p.y), to(std::clamp(p.x, p.box.x0, p.box.x1), std::clamp(p.y, p.box.y0, p.box.y1));
    dl->AddLine(at, to, paper, metrics::stroke(3.5f));
    if (behind[i]) { // the sign is on the far side of the part
      const float dx = to.x - at.x, dy = to.y - at.y, len = std::max(1.0f, std::sqrt(dx * dx + dy * dy));
      const float dash = metrics::px(5);
      for (float d = 0.0f; d < len; d += dash * 2.0f) {
        const float e = std::min(len, d + dash);
        dl->AddLine({at.x + dx * d / len, at.y + dy * d / len}, {at.x + dx * e / len, at.y + dy * e / len},
                    Palette::toU32(color), metrics::stroke(1.5f));
      }
    } else {
      dl->AddLine(at, to, Palette::toU32(color), metrics::stroke(1.5f));
    }
    dl->AddCircleFilled(at, metrics::px(4), paper);
    if (behind[i]) dl->AddCircle(at, metrics::px(3), Palette::toU32(color), 0, metrics::stroke(1.5f));
    else dl->AddCircleFilled(at, metrics::px(3), Palette::toU32(color));
  }
  for (std::size_t i = 0; i < places.size(); ++i) {
    if (!places[i].placed) continue;
    const Condition &c = conditions_[owner[i]];
    const LayoutBox &box = places[i].box;
    if (drawBox(box, texts[i], conditionColor(render::bcFamily(c.sign.kind)), setup && c.selected))
      hotCondition = owner[i];
    if (setup) callouts_.push_back({{box.x0, box.y0, box.x1, box.y1}, owner[i], -1});
  }
  dl->PopClipRect();

  if (hotCondition < 0 && hotStep < 0) return;
  ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  kit::tooltip(hotStep >= 0 ? "Click to fix this." : "Click to open its settings.");
  if (!ImGui::IsMouseClicked(ImGuiMouseButton_Left)) return;
  disarmTool(st);
  toolFaces_.clear();
  runPage_ = RunPageView{};
  panelOpen_ = true;
  if (hotStep >= 0) {
    goToSetupStep(st, s, steps[hotStep]);
    return;
  }
  const Condition &c = conditions_[hotCondition];
  node_ = c.node;
  loadIdx_ = c.load;
  calloutPointer_ = c.pointer;
  if (!c.pointer.empty()) topoBcView_.focusPointer = c.pointer;
  else if (c.node == SimNode::Fixtures) requestFocus("fixtures");
  else if (c.node == SimNode::Load) requestFocus("load");
}

} // namespace ui
