// SimManager viewport: face picks into wells, BC preview faces, mesh preview, indicator glyphs.
#include "sim_manager_internal.h"
#include "../property_manager.h"
#include "sim_interaction.h"

#include <cfloat>
#include <cstdio>

#include "engine_backend.h" // engine::daemonMode — server-owned export paths

namespace ui {

// ---------------------------------------------------------------- viewport
// pick mux

bool SimManager::wantsViewportFacePick(AppState &st) const {
  if (st.leftPaneTab != AppState::LP_Simulation)
    return false;
  // Engine work in flight does not end a pick (saving the previous face is such work): the click
  // is held until the queue is idle, like a form's.
  if (runUi().running || motionRun_ || prepInFlight_ || meshPreviewPending_)
    return false;
  if (st.propertyManager && st.propertyManager->active())
    return false; // PM owns picks first
  if (hydraulic_.isOpen())
    return false; // the Hydraulics panel owns the pane and takes no viewport picks
  if (piping_.isOpen())
    return piping_.wantsFacePick(); // the Piping panel owns the pane (and its picks)
  if (armedWell_ < 0 || !panelOpen_)
    return false; // the panel showing the active tool must be open
  if (armedWell_ == kArmFlowDirection)
    return sel_ >= 0 && sel_ < (int)studies_.size() &&
           isFlowFamily(studies_[sel_].type) && node_ == SimNode::Boundaries;
  return sel_ >= 0 && sel_ < (int)studies_.size();
}

bool SimManager::routeFacePick(AppState &st, const nlohmann::json &selector,
                               uint32_t body, uint32_t topo) {
  if (!wantsViewportFacePick(st))
    return false;
  if (selector.value("kind", std::string()) != "face")
    return false;
  if (piping_.isOpen())
    return piping_.routeFacePick(st, selector, body, topo);
  Study &s = studies_[sel_];
  if (armedWell_ == kArmFlowDirection) {
    if (!isFlowFamily(s.type) || node_ != SimNode::Boundaries)
      return false;
    const auto key = (static_cast<uint64_t>(body) << 32) | topo;
    const auto normal = st.faceNormalCache.find(key);
    if (normal == st.faceNormalCache.end())
      return false;
    double length2 = 0.0;
    for (int k = 0; k < 3; ++k)
      length2 += static_cast<double>(normal->second[k]) * normal->second[k];
    if (!std::isfinite(length2) || length2 <= 1e-12) {
      st.toast(ui::ToastLevel::Warn, "This face has no usable normal. Pick another face.");
      return true;
    }
    const double length = std::sqrt(length2);
    // The stream runs into the inlet face, against its outward normal.
    for (int k = 0; k < 3; ++k)
      s.flowFaceDirection[k] = static_cast<float>(0.0 - normal->second[k] / length);
    s.flowUseFaceDirection = true;
    s.flowAoA = 0.0f;
    s.flowSideslip = 0.0f;
    armedWell_ = -1;
    persist(st, s);
    st.toast(ui::ToastLevel::Info, "The flow now runs straight into this face.");
    return true;
  }
  if (s.type == StudyType::Topology) {
    // Topology wells live in the canonical study JSON, addressed by the armed pointer.
    if (armedWell_ != kArmTopology || topoBcView_.armedPointer.empty() ||
        topologyRunActive())
      return false;
    std::size_t count = 0;
    const int changed = topology::toggleFace(s.topo, topoBcView_.armedPointer, selector,
                                             body, topo, &count);
    if (changed == 0) {
      topoBcView_.armedPointer.clear();
      armedWell_ = -1;
      return false;
    }
    persist(st, s);
    st.toast(ui::ToastLevel::Info,
             std::string(changed > 0 ? "Added face (" : "Removed face (") +
                 std::to_string(count) + " in this selection)");
    return true;
  }
  if (armedTool(s).empty())
    return false;
  applyToolFace(st, s, selector, body, topo, true);
  return true;
}

// ---------------------------------------------------------------- setup tools

namespace simmgr {
// The entry owning a faces array ("/loads/0/faces" -> "/loads/0").
std::string entryPointer(const std::string &faces) {
  const auto cut = faces.rfind('/');
  return cut == std::string::npos ? std::string() : faces.substr(0, cut);
}

std::string topologyToolAt(const nlohmann::json &study, const std::string &faces) {
  const auto has = [&](const char *part) { return faces.find(part) != std::string::npos; };
  if (has("/preserve/")) return "preserve";
  if (has("/exclude/")) return "exclude";
  if (has("/flow/inlets/")) return "inlet";
  if (has("/flow/outlets/")) return "outlet";
  if (has("/flow/walls/")) return "wall";
  if (has("/thermal/fixtures/")) return "temperature";
  if (has("/fixtures/")) return "fixture";
  if (!has("/loads/")) return {};
  const nlohmann::json::json_pointer entry(entryPointer(faces));
  if (!study.contains(entry) || !study[entry].is_object()) return {};
  return study[entry].value("type", std::string());
}
} // namespace simmgr

namespace {
struct TopologyTool {
  const char *token;
  topology::EntryKind kind;
};
constexpr TopologyTool kTopologyTools[] = {
    {"fixture", topology::EntryKind::Fixture},
    {"force", topology::EntryKind::ForceLoad},
    {"pressure", topology::EntryKind::PressureLoad},
    {"temperature", topology::EntryKind::ThermalFixture},
    {"flux", topology::EntryKind::ThermalFlux},
    {"power", topology::EntryKind::ThermalPower},
    {"convection", topology::EntryKind::ThermalConvection},
    {"inlet", topology::EntryKind::FlowInlet},
    {"outlet", topology::EntryKind::FlowOutlet},
    {"wall", topology::EntryKind::FlowWall},
    {"preserve", topology::EntryKind::PreserveFaces},
    {"exclude", topology::EntryKind::ExcludeFaces}};

// Drop an entry a tool created that never got a face or a value.
bool dropUntouchedEntry(nlohmann::json &study, const std::string &faces) {
  const std::string entry = entryPointer(faces);
  if (entry.empty()) return false;
  const nlohmann::json::json_pointer pointer(entry);
  if (!study.contains(pointer) || !study[pointer].is_object()) return false;
  for (const auto &field : study[pointer].items())
    if (field.key() != "type" && !(field.key() == "faces" && field.value().empty())) return false;
  auto &list = study[pointer.parent_pointer()];
  if (!list.is_array()) return false;
  list.erase(static_cast<std::size_t>(std::stoul(pointer.back())));
  return true;
}

const char *loadToken(const Study &s, const SimLoad &load) {
  if (s.type == StudyType::ThermalFea)
    return load.thermalKind == 1 ? "convection" : "flux";
  return load.mass ? "mass" : load.pressure ? "pressure" : "force";
}

bool sameValues(const Study &s, const SimLoad &a, const SimLoad &b) {
  if (s.type == StudyType::ThermalFea)
    return a.thermalKind == 1 ? a.hWm2k == b.hWm2k && a.tAmbC == b.tAmbC : a.fluxWm2 == b.fluxWm2;
  if (a.mass)
    return a.massG == b.massG && a.placed == b.placed && std::equal(std::begin(a.at), std::end(a.at), std::begin(b.at)) &&
           std::equal(std::begin(a.size), std::end(a.size), std::begin(b.size));
  return a.pressure ? a.pressureMpa == b.pressureMpa
                    : std::equal(std::begin(a.vec), std::end(a.vec), std::begin(b.vec));
}

std::string faceCount(std::size_t n) {
  return std::to_string(n) + (n == 1 ? " face" : " faces");
}
} // namespace

std::string SimManager::armedTool(const Study &s) const {
  if (armedWell_ == kArmTopology)
    return s.type == StudyType::Topology ? topologyToolAt(s.topo, topoBcView_.armedPointer)
                                         : std::string();
  if (armedWell_ == 0) return s.type == StudyType::ThermalFea ? "temperature" : "fixture";
  if (armedWell_ == kArmRoller) return "roller";
  if (armedWell_ == kArmBolt) return "bolt";
  if (armedWell_ == kArmWeld) return "weld";
  if (armedWell_ == kArmTool) return loadToken(s, toolLoad_);
  if (armedWell_ > 0 && armedWell_ <= (int)s.loads.size())
    return loadToken(s, s.loads[armedWell_ - 1]);
  return {};
}

SimLoad *SimManager::armedLoad(Study &s) {
  if (armedWell_ == kArmTool) return &toolLoad_;
  return armedWell_ > 0 && armedWell_ <= (int)s.loads.size() ? &s.loads[armedWell_ - 1] : nullptr;
}

std::string SimManager::pickHint(AppState &st) const {
  if (piping_.isOpen() || !wantsViewportFacePick(st)) return {};
  if (armedWell_ == kArmFlowDirection)
    return "Click the face the flow runs into. Esc to cancel.";
  if (armedWell_ == kArmBolt)
    return "Bolt: click holes to add or remove bolts. Esc to finish.";
  if (armedWell_ == kArmWeld)
    return "Weld: click the lines where two parts or plates meet to add or remove welds. Esc to finish.";
  const Study &s = studies_[sel_];
  const std::string token = armedTool(s);
  for (const SetupTool &tool : setupTools(s, node_))
    if (token == tool.token)
      return std::string(tool.label) + ": click faces to add or remove them. Esc to finish.";
  return "Click faces to add or remove them. Esc to finish.";
}

SimLoad SimManager::newToolLoad(AppState &st, const Study &s, const std::string &token) const {
  SimLoad load;
  if (unitSys(st).us) {
    load.vec[2] = -222.411f;      // 50 lbf
    load.pressureMpa = 0.689476f; // 100 psi
  }
  load.pressure = token == "pressure";
  load.mass = token == "mass";
  load.thermalKind = token == "convection" ? 1 : 0;
  // Start from the values last used in this study.
  for (auto it = s.loads.rbegin(); it != s.loads.rend(); ++it)
    if (!nativeFacesetLoad(*it) && token == loadToken(s, *it)) {
      std::copy(std::begin(it->vec), std::end(it->vec), std::begin(load.vec));
      load.pressureMpa = it->pressureMpa;
      load.massG = it->massG;
      load.fluxWm2 = it->fluxWm2;
      load.hWm2k = it->hWm2k;
      load.tAmbC = it->tAmbC;
      break;
    }
  return load;
}

void SimManager::removeLoad(Study &s, int index) {
  const int count = (int)s.loads.size();
  s.loads.erase(s.loads.begin() + index);
  if (armedWell_ == index + 1)
    armedWell_ = -1;
  else if (armedWell_ > index + 1 && armedWell_ <= count)
    --armedWell_;
  if (loadIdx_ == index)
    loadIdx_ = -1;
  else if (loadIdx_ > index)
    --loadIdx_;
}

void SimManager::unbindEmptyLoad(Study &s) {
  if (armedWell_ < 1 || armedWell_ > (int)s.loads.size()) return;
  const int index = armedWell_ - 1;
  if (!s.loads[index].faces.empty()) return;
  toolLoad_ = s.loads[index];
  removeLoad(s, index);
  armedWell_ = kArmTool;
}

bool SimManager::stampFixture(AppState &st, Study &s, nlohmann::json &selector, uint32_t body,
                              uint32_t topo, bool roller) {
  if (s.type == StudyType::ThermalFea) {
    // Faces saved without their own temperature keep the one they were solved with.
    for (auto &pick : s.fixtures.picks)
      if (pick.selector.is_object() && !pick.selector.contains("temp_c"))
        pick.selector["temp_c"] = s.thermFixTempC;
    selector["temp_c"] = s.thermFixTempC;
    return true;
  }
  selector.erase("dofs");
  if (!roller)
    return true;
  const auto normal = st.faceNormalCache.find((static_cast<uint64_t>(body) << 32) | topo);
  if (selector.value("surf", nlohmann::json()) == "plane" && normal != st.faceNormalCache.end())
    for (int axis = 0; axis < 3; ++axis)
      if (std::fabs(normal->second[axis]) > 0.9999f) {
        selector["dofs"] = nlohmann::json::array({axis});
        return true;
      }
  st.toast(ui::ToastLevel::Warn,
           "A roller needs a flat face square to X, Y or Z. Use a fixture on this face.");
  return false;
}

void SimManager::applyToolFace(AppState &st, Study &s, nlohmann::json selector, uint32_t body,
                               uint32_t topo, bool toggle) {
  selector["_pick"] = {{"body", body}, {"topo", topo}};
  const auto findIn = [&](SimWell &well) {
    return std::find_if(well.picks.begin(), well.picks.end(), [&](const SimSel &pick) {
      return sameFace(pick, selector, body, topo);
    });
  };
  std::string message;
  if (armedWell_ == 0 || armedWell_ == kArmRoller) {
    const bool thermal = s.type == StudyType::ThermalFea;
    const std::string what = thermal ? "fixed temperature"
                             : armedWell_ == kArmRoller ? "roller" : "fixture";
    if (!stampFixture(st, s, selector, body, topo, armedWell_ == kArmRoller))
      return;
    const char *key = thermal ? "temp_c" : "dofs";
    const auto setting = [&](const nlohmann::json &pick) {
      return pick.is_object() ? pick.value(key, nlohmann::json()) : nlohmann::json();
    };
    auto &picks = s.fixtures.picks;
    const auto found = findIn(s.fixtures);
    const std::pair<uint32_t, uint32_t> id(body, topo);
    toolFaces_.erase(std::remove(toolFaces_.begin(), toolFaces_.end(), id), toolFaces_.end());
    if (found != picks.end() && setting(found->selector) == setting(selector)) {
      if (!toggle) return;
      picks.erase(found);
      message = "Removed face from " + what;
    } else {
      const bool added = found == picks.end();
      if (!added)
        found->selector.erase(key);
      if (!added && selector.contains(key))
        found->selector[key] = selector[key];
      if (added)
        picks.push_back({selector, body, topo});
      toolFaces_.push_back(id);
      message = (added ? "Added face to " : "Changed face to ") + what;
    }
    message += " (" + faceCount(picks.size()) + " held)";
  } else {
    const SimLoad *active = armedLoad(s);
    if (!active) return;
    const SimLoad values = *active;
    const std::string what = loadToken(s, values);
    int index = armedWell_ == kArmTool ? -1 : armedWell_ - 1;
    if (index >= 0 && findIn(s.loads[index].faces) != s.loads[index].faces.picks.end()) {
      if (!toggle) return;
      s.loads[index].faces.picks.erase(findIn(s.loads[index].faces));
      message = "Removed face from " + what + " (" + faceCount(s.loads[index].faces.picks.size()) +
                " left)";
      unbindEmptyLoad(s);
    } else {
      // The face may already carry this kind of load: the same values mean "take it off", other
      // values replace it. Two different forces on one face add up, so those stay.
      bool removed = false, replaced = false;
      for (int i = (int)s.loads.size() - 1; i >= 0; --i) {
        SimLoad &other = s.loads[i];
        if (i == index || nativeFacesetLoad(other) || what != loadToken(s, other)) continue;
        const auto found = findIn(other.faces);
        if (found == other.faces.picks.end()) continue;
        const bool same = sameValues(s, other, values);
        if (same && !toggle) return;
        if (!same && what == "force") continue;
        other.faces.picks.erase(found);
        (same ? removed : replaced) = true;
        if (other.faces.empty()) {
          removeLoad(s, i);
          if (index > i) --index;
        }
      }
      if (removed) {
        message = "Removed face from " + what;
      } else {
        if (index < 0) {
          s.loads.push_back(values);
          index = (int)s.loads.size() - 1;
          armedWell_ = index + 1;
        }
        s.loads[index].faces.picks.push_back({selector, body, topo});
        loadIdx_ = index;
        message = (replaced ? "Replaced the " + what + " on this face"
                            : "Added face to " + what) +
                  " (" + faceCount(s.loads[index].faces.picks.size()) + ")";
      }
    }
  }
  persist(st, s);
  st.toast(ui::ToastLevel::Info, message);
}

void SimManager::takeSelection(AppState &st) {
  Study &s = studies_[sel_];
  std::vector<core::SelItem> waiting;
  std::vector<nlohmann::json> topologyFaces;
  bool other = false;
  const auto selected = st.selection.items();
  if (wantsJointPick(st)) {
    for (const auto &item : selected)
      if (item.hit.kind == render::PickKind::Face || item.hit.kind == render::PickKind::Edge)
        pickJoint(st, item.hit.kind == render::PickKind::Edge ? "edge" : "face", item.hit.body_id,
                  item.hit.topo_id, false);
    st.selection.clear();
    return;
  }
  for (const auto &item : selected) {
    if (item.hit.kind != render::PickKind::Face) {
      other = true;
      continue;
    }
    if (item.pending_resolve) { // still resolving: the pick router delivers it to the armed well
      waiting.push_back(item);
      waiting.back().resolve_request = 0;
      continue;
    }
    // An ordinary selection keeps the component's own frame; the solver reads the placed face.
    std::string error;
    const std::string placed = st.docMirror.resolvePick(st.worker, item.hit.body_id, "face",
                                                        item.hit.topo_id, error, true);
    if (placed.empty()) {
      st.toast(ui::ToastLevel::Warn, error);
      continue;
    }
    auto selector = nlohmann::json::parse(placed, nullptr, false);
    if (!sim::validFace(selector, item.hit.body_id, item.hit.topo_id)) continue;
    if (armedWell_ == kArmFlowDirection) {
      if (routeFacePick(st, selector, item.hit.body_id, item.hit.topo_id)) break; // takes one face
    } else if (armedWell_ == kArmTopology) {
      selector["_pick"] = {{"body", item.hit.body_id}, {"topo", item.hit.topo_id}};
      topologyFaces.push_back(std::move(selector));
    } else {
      applyToolFace(st, s, selector, item.hit.body_id, item.hit.topo_id, false);
    }
  }
  if (!topologyFaces.empty() &&
      topology::appendFaces(s.topo, topoBcView_.armedPointer, topologyFaces) > 0)
    persist(st, s);
  if (other)
    st.toast(ui::ToastLevel::Info, "Setup tools take faces; the selected edges and points "
                                   "were left out.");
  if (waiting.empty())
    st.selection.clear();
  else
    st.selection.mutableItems() = std::move(waiting);
}

void SimManager::disarmTool(AppState &st) {
  if (armedWell_ == kArmTopology && sel_ >= 0 && sel_ < (int)studies_.size()) {
    Study &s = studies_[sel_];
    if (dropUntouchedEntry(s.topo, topoBcView_.armedPointer))
      persist(st, s);
    topoBcView_.armedPointer.clear();
  }
  armedWell_ = -1;
}

void SimManager::activateTool(AppState &st, const std::string &token) {
  Study &s = studies_[sel_];
  disarmTool(st);
  st.leftPaneTab = AppState::LP_Simulation;
  st.revealSimManager = true;
  runPage_ = RunPageView{};
  panelOpen_ = true;
  toolFaces_.clear();
  requestFocus("setup_tools");
  if (s.type == StudyType::Topology) {
    syncTopologyViews(s);
    const auto tool = std::find_if(std::begin(kTopologyTools), std::end(kTopologyTools),
                                   [&](const TopologyTool &t) { return token == t.token; });
    if (tool == std::end(kTopologyTools)) return;
    const bool region = token == "preserve" || token == "exclude";
    // Supports and regions carry no value of their own, so more faces join the entry in place.
    std::string ptr;
    if (region || token == "fixture")
      for (const auto &well : topology::listWells(s.topo))
        if (well.pointer != "/build_plate/faces" && topologyToolAt(s.topo, well.pointer) == token &&
            well.pointer.rfind("/load_cases", 0) != 0)
          ptr = well.pointer;
    if (ptr.empty()) {
      // With load cases, a new load lands in the case selected in the editor (else case 1).
      int loadCase = -1;
      if ((token == "force" || token == "pressure") && s.topo.contains("load_cases") &&
          s.topo["load_cases"].is_array() && !s.topo["load_cases"].empty())
        loadCase = topoBcView_.loadCase >= 0 &&
                           topoBcView_.loadCase < (int)s.topo["load_cases"].size()
                       ? topoBcView_.loadCase : 0;
      ptr = topology::addEntry(s.topo, tool->kind, loadCase);
      persist(st, s);
    }
    node_ = region ? SimNode::Regions : SimNode::Boundaries;
    topoBcView_.armedPointer = ptr;
    topoBcView_.focusPointer = ptr;
    armedWell_ = ptr.empty() ? -1 : kArmTopology;
  } else if (token == "fixture" || token == "temperature" || token == "roller") {
    node_ = SimNode::Fixtures;
    loadIdx_ = -1;
    armedWell_ = token == "roller" ? kArmRoller : 0;
  } else if (token == "bolt" || token == "weld") {
    node_ = SimNode::Study;
    loadIdx_ = -1;
    armedWell_ = token == "bolt" ? kArmBolt : kArmWeld;
  } else {
    node_ = SimNode::Load;
    loadIdx_ = -1;
    toolLoad_ = newToolLoad(st, s, token);
    armedWell_ = kArmTool;
  }
  takeSelection(st);
}

bool SimManager::routeSetupDrop(AppState& st, const std::string& tool,
                                const nlohmann::json& selector, uint32_t body, uint32_t topo) {
  if (st.activeWorkspace != AppState::Workspace::Simulate || st.simManager != this ||
      !st.docMirror.hasDoc() || sel_ < 0 || sel_ >= static_cast<int>(studies_.size()) ||
      (st.propertyManager && st.propertyManager->active()) || st.rpc.interactionBusy() ||
      runUi().running || motionRun_ || prepInFlight_ || meshPreviewPending_ ||
      piping_.isOpen() || hydraulic_.isOpen() ||
      !sim::validFace(selector, body, topo))
    return false;
  Study& s = studies_[sel_];
  const auto tools = setupTools(s, node_);
  if (s.type == StudyType::Topology || tool == "bolt" || tool == "weld" ||
      std::none_of(tools.begin(), tools.end(), [&](const SetupTool &t) { return tool == t.token; }))
    return false;
  if (st.faceNormalCache.find((static_cast<uint64_t>(body) << 32) | topo) ==
      st.faceNormalCache.end())
    return false;
  if (tool == "fixture" || tool == "temperature" || tool == "roller") {
    toolFaces_.clear();
    armedWell_ = tool == "roller" ? kArmRoller : 0;
    applyToolFace(st, s, selector, body, topo, false);
    node_ = SimNode::Fixtures;
    requestFocus("fixtures");
  } else {
    const auto compatible = [&](const SimLoad &load) {
      return !nativeFacesetLoad(load) && tool == loadToken(s, load);
    };
    int index = -1;
    // Repeated deliveries to the same face and role are copies, never toggles or new loads.
    for (int i = 0; i < static_cast<int>(s.loads.size()); ++i)
      if (compatible(s.loads[i]) &&
          std::any_of(s.loads[i].faces.picks.begin(), s.loads[i].faces.picks.end(),
                      [&](const SimSel &pick) { return sameFace(pick, selector, body, topo); })) {
        index = i;
        break;
      }
    if (index < 0) {
      // The active tool's values, else the selected load of this kind, else a new load.
      if (armedTool(s) != tool) {
        if (loadIdx_ >= 0 && loadIdx_ < static_cast<int>(s.loads.size()) &&
            compatible(s.loads[loadIdx_])) {
          armedWell_ = loadIdx_ + 1;
        } else {
          toolLoad_ = newToolLoad(st, s, tool);
          armedWell_ = kArmTool;
        }
      }
      applyToolFace(st, s, selector, body, topo, false);
      index = loadIdx_;
    }
    loadIdx_ = index;
    node_ = SimNode::Load;
    requestFocus("load");
  }
  armedWell_ = -1;
  panelOpen_ = true;
  st.leftPaneTab = AppState::LP_Simulation;
  st.revealSimManager = true;
  return true;
}

// ---------------------------------------------------------------- pick identity after a rebuild

void SimManager::applyPickIdentity(AppState &st, const std::string &studyId,
                                   const nlohmann::json &clean, uint32_t body, uint32_t topo) {
  for (auto &s : studies_) {
    if (s.id != studyId)
      continue;
    const auto apply = [&](SimWell &well) {
      for (auto &pick : well.picks) {
        nlohmann::json selector = pick.selector;
        selector.erase("_pick");
        if (selector != clean)
          continue;
        pick.pickBody = body;
        pick.pickTopo = topo;
      }
    };
    apply(s.fixtures);
    for (auto &load : s.loads)
      apply(load.faces);
    if (s.type == StudyType::Topology)
      topology::restampPick(s.topo, clean, body, topo);
    return;
  }
}

void SimManager::syncPickIdentities(AppState &st) {
  const auto mesh = st.docMeshAnalysisOwner.lock();
  if (!mesh || sel_ < 0 || sel_ >= (int)studies_.size() || st.rpc.interactionBusy() ||
      st.committedMeshDocId != st.docMirror.docId() ||
      st.committedMeshRevision != st.docMirror.revision())
    return;
  if (pickMesh_.lock() != mesh) {
    pickMesh_ = mesh;
    ++pickMeshGen_;
    pickIds_.clear();
    heatPicksAsked_.clear();
  }
  Study &s = studies_[sel_];
  std::vector<nlohmann::json> pending;
  const auto collect = [&](SimWell &well) {
    for (auto &pick : well.picks) {
      if (pick.pickMesh == pickMeshGen_)
        continue;
      pick.pickMesh = pickMeshGen_;
      if (!pick.selector.is_object() || pick.selector.value("kind", std::string()) != "face")
        continue;
      nlohmann::json clean = pick.selector;
      clean.erase("_pick");
      if (std::find(pending.begin(), pending.end(), clean) == pending.end())
        pending.push_back(std::move(clean));
    }
  };
  if (s.type == StudyType::Topology) {
    if (s.topoPickMesh != pickMeshGen_)
      pending = topology::wellSelectors(s.topo);
    s.topoPickMesh = pickMeshGen_;
  } else {
    collect(s.fixtures);
    for (auto &load : s.loads)
      collect(load.faces);
    // The faces of the heat in a stress study. Asked for once per model, also when there is no answer.
    Study made;
    if (const Study *source = heatSource(s, made)) {
      const auto ask = [&](const SimWell &well) {
        for (const auto &pick : well.picks) {
          if (!pick.selector.is_object() || pick.selector.value("kind", std::string()) != "face") continue;
          nlohmann::json clean = pick.selector;
          clean.erase("_pick");
          if (!pickIds_.count(clean.dump()) && heatPicksAsked_.insert(clean.dump()).second) pending.push_back(std::move(clean));
        }
      };
      ask(source->fixtures);
      for (const auto &load : source->loads) ask(load.faces);
    }
  }
  for (auto &clean : pending) {
    const std::string key = clean.dump();
    const auto [known, first] = pickIds_.try_emplace(key);
    if (!first) { // a reply still on its way is applied to whatever holds the selector then
      if (known->second)
        applyPickIdentity(st, s.id, clean, known->second->first, known->second->second);
      continue;
    }
    nlohmann::json params = {{"doc_id", st.docMirror.docId()}, {"selector", clean}, {"max_n", 1}};
    st.rpc.call("doc_face_points", std::move(params),
                [this, &st, studyId = s.id, name = s.name, clean, key, gen = pickMeshGen_,
                 lifetime = std::weak_ptr<int>(rpcLifetime_)](const core::RpcResult &r) {
                  if (lifetime.expired() || gen != pickMeshGen_)
                    return;
                  const auto settle = [&](uint32_t body, uint32_t topo) {
                    pickIds_[key] = std::make_pair(body, topo);
                    applyPickIdentity(st, studyId, clean, body, topo);
                  };
                  // Only the engine's own refusal means the face is gone.
                  if (r.result.is_object() && r.result.value("code", std::string()) == "invalid_op") {
                    settle(0, 0);
                    st.toast(ui::ToastLevel::Warn,
                             "A face used by " + name +
                                 " no longer exists. Remove it and pick the face again.");
                  } else if (r.ok && r.result.is_object() && r.result.contains("pick")) {
                    settle(r.result["pick"].value("body", 0u),
                           r.result["pick"].value("topo", 0u));
                  } else {
                    pickIds_.erase(key); // no answer: ask again after the next edit
                  }
                },
                30000);
  }
}

// ---------------------------------------------------------------- previews

bool SimManager::previewActive(AppState &st) const {
  if (st.leftPaneTab != AppState::LP_Simulation)
    return false;
  if (st.colormapOn)
    return false; // don't stack tints over a result colormap
  if (piping_.isOpen() || hydraulic_.isOpen())
    return false; // the Piping / Hydraulics panel owns the pane (Piping overlays its run polylines)
  return sel_ >= 0 && sel_ < (int)studies_.size();
}

void SimManager::collectTopologyBoxes(std::vector<float> &preserveBoxSegs,
                                      std::vector<float> &excludeBoxSegs) const {
  if (sel_ < 0 || sel_ >= (int)studies_.size() ||
      studies_[sel_].type != StudyType::Topology)
    return;
  topology::collectRegionBoxSegments(studies_[sel_].topo, true, preserveBoxSegs);
  topology::collectRegionBoxSegments(studies_[sel_].topo, false, excludeBoxSegs);
}

void SimManager::clearMeshPreview() {
  const bool hadGeometry = !meshPreviewSegs_.empty();
  meshPreviewSegs_.clear();
  meshPreviewStudyId_.clear();
  meshPreviewElemsTotal_ = meshPreviewElemsUsed_ = 0;
  meshPreviewEdgesTotal_ = meshPreviewEdgesShown_ = 0;
  meshPreviewCoarse_ = false;
  if (hadGeometry)
    bumpOverlayGeneration();
}

void SimManager::previewMesh(AppState &st, Study &s) {
  if (!st.docMirror.hasDoc())
    return;
  if (meshPreviewPending_) {
    st.toast(ui::ToastLevel::Info, "Mesh preview already in progress…");
    return;
  }
  // Export + sim_mesh are long (up to 180s). AsyncRpc keeps the UI
  // live. Daemon/WASM: empty path → hostd picks a server temp under
  // chudware_cpp_docs.
  const std::string stepPath =
      engine::daemonMode() ? std::string()
                           : (appdataAppDir() + "/cache/sim_mesh_preview.step");
  const std::string studyId = s.id;
  const int meshOrder = s.meshOrder;
  meshPreviewPending_ = true;
  st.toast(ui::ToastLevel::Info, "Meshing… (UI stays interactive)");
  ++st.rebuildsInFlight;
  nlohmann::json exportParams = {{"doc_id", st.docMirror.docId()},
                                 {"path", stepPath}};
  st.rpc.call(
      "doc_export_step", std::move(exportParams),
      [this, &st, studyId, meshOrder, stepPath](const core::RpcResult &r) {
        if (!r.ok || (r.result.is_object() && r.result.contains("code"))) {
          --st.rebuildsInFlight;
          meshPreviewPending_ = false;
          st.toast(ui::ToastLevel::Error, "Mesh preview: export failed");
          return;
        }
        std::string path = r.result.value("path", stepPath);
        nlohmann::json params = {{"step_path", path}};
        Study *sp = nullptr;
        for (auto &ss : studies_)
          if (ss.id == studyId) {
            sp = &ss;
            break;
          }
        if (sp) {
          addMeshParams(params, *sp, meshOrder,
                        supportsLearnedAdvisor(sp->type));
          // The mesh follows what joins the bodies, and is finer under the heads and nuts of bolts.
          addBodyJoints(params, studyToJson(*sp), sp->type);
          // A contact study does not refine itself, whatever was ticked before.
          const bool refines = sp->adaptEnabled && sp->type != StudyType::Contact;
          if (vibrates(sp->type))
            params["for_study"] = "vibration";
          else if (!refines && (isStaticFamily(sp->type) || sp->type == StudyType::Fatigue))
            params["for_study"] = "static";
          // These studies make it finer beside sharp inner corners too, except when they refine it themselves.
          if (takesWeight(sp->type) && !refines)
            params["inner_corner_ratio"] = 4.0;
        } else
          params["order"] = meshOrder;
        st.rpc.call(
            "sim_mesh", std::move(params),
            [this, &st, studyId, meshOrder](const core::RpcResult &r2) {
              --st.rebuildsInFlight;
              meshPreviewPending_ = false;
              if (!r2.ok) {
                st.toast(ui::ToastLevel::Error, "Mesh preview: " + r2.err);
                st.addLog("[sim] sim_mesh failed: " + r2.err);
                return;
              }
              const auto &res = r2.result;
              if (res.contains("code") || !res.value("ok", true)) {
                const std::string msg =
                    res.contains("code") ? res.value("message", std::string())
                    : res.contains("error") ? res.value("error", std::string())
                                            : std::string("meshing failed");
                st.toast(ui::ToastLevel::Error,
                         msg.empty() ? "Mesh preview: meshing failed" : msg);
                st.addLog("[sim] sim_mesh failed: " + msg);
                return;
              }
              Study *s = nullptr;
              for (auto &ss : studies_)
                if (ss.id == studyId) {
                  s = &ss;
                  break;
                }
              if (!s)
                return;
              s->nNodes = res.value("n_nodes", 0);
              s->nElems = res.value("n_elems", 0);
              const double minVol = res.value("min_tet_volume_mm3", 0.0);
              const double edgeRatio = res.value("max_tet_edge_ratio", 0.0);
              s->meshAspectMin = (float)res.value("aspect_min", 0.0);
              s->meshAspectAvg = (float)res.value("aspect_avg", 0.0);
              s->meshAspectMax = (float)res.value("aspect_max", 0.0);
              s->meshJacobianMin = (float)res.value("jacobian_min", 0.0);
              s->meshPctPoor = (float)res.value("pct_poor", 0.0);
              s->meshAspectHist.clear();
              if (res.contains("aspect_hist") && res["aspect_hist"].is_array())
                for (const auto &b : res["aspect_hist"])
                  s->meshAspectHist.push_back((float)b.get<int>());
              s->meshHasQuality = s->nElems > 0;
              s->meshTypeUsed =
                  res.value("mesh_type_used", std::string());
              s->meshNote = res.value("note", std::string());
              clearMeshPreview();
              meshPreviewStudyId_ = s->id;
              if (!res.contains("points") || !res.contains("tets") ||
                  !res["points"].is_array() || !res["tets"].is_array()) {
                st.toast(ui::ToastLevel::Info,
                         "Mesh: " + std::to_string(s->nNodes) + " nodes, " +
                             std::to_string(s->nElems) + " elements");
                return;
              }
              const auto &P = res["points"];
              const auto &T = res["tets"];
              const int stride =
                  res.value("nodes_per_elem", meshOrder == 2 ? 10 : 4);
              const int nT =
                  (stride > 0) ? (int)(T.size() / (size_t)stride) : 0;
              // Deterministic graduated edge decimation under a FIXED display
              // budget. The old code emitted nothing above 250k elements, so a
              // large study silently blanked its preview with no explanation.
              // Now every mesh yields a bounded wireframe:
              //   Tier A (<= kPreviewBoundaryElems): the exact boundary-face
              //     wireframe, unchanged from before.
              //   Tier B (larger): keep every elemStride'th element and emit
              //     that subset's element edges. Sampling breaks adjacency, so
              //     boundary extraction would return every face of every
              //     sampled element anyway — this is the same coarse wire cloud
              //     for a fraction of the work. Flagged meshPreviewCoarse_ so
              //     the UI never presents it as the true surface mesh.
              // Both tiers then pass through a uniform edge stride so the
              // emitted segment count never exceeds kPreviewSegmentBudget.
              // Every selection is index-strided: same mesh in, identical bytes
              // out, no time/randomness/frame dependence.
              meshPreviewElemsTotal_ = nT > 0 ? (size_t)nT : 0;
              if (nT > 0) {
                const size_t nP = P.size() / 3;
                auto elNode = [&](size_t e, int k) {
                  return T[e * (size_t)stride + (size_t)k].get<int>();
                };
                std::vector<std::pair<int, int>> edges;
                std::unordered_set<uint64_t> seenEdge;
                auto addEdge = [&](int a, int b) {
                  if (a == b || a < 0 || b < 0 || (size_t)a >= nP ||
                      (size_t)b >= nP)
                    return;
                  if (a > b)
                    std::swap(a, b);
                  const uint64_t k = ((uint64_t)(uint32_t)a << 32) | (uint32_t)b;
                  if (!seenEdge.insert(k).second)
                    return;
                  edges.emplace_back(a, b);
                };
                meshPreviewCoarse_ =
                    meshPreviewElemsTotal_ > kPreviewBoundaryElems;
                if (meshPreviewCoarse_) {
                  const size_t elemStride = budgetStrideFor(
                      meshPreviewElemsTotal_, kPreviewSampleElems);
                  static const int tetE[6][2] = {{0, 1}, {0, 2}, {0, 3},
                                                 {1, 2}, {1, 3}, {2, 3}};
                  static const int hexE[12][2] = {
                      {0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6},
                      {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
                  const int(*el)[2] = (stride == 8) ? hexE : tetE;
                  const int nEl = (stride == 8) ? 12 : 6;
                  size_t used = 0;
                  for (size_t e = 0; e < meshPreviewElemsTotal_;
                       e += elemStride, ++used)
                    for (int k = 0; k < nEl; ++k)
                      addEdge(elNode(e, el[k][0]), elNode(e, el[k][1]));
                  meshPreviewElemsUsed_ = used;
                } else if (stride == 8) {
                  static const int hexF[6][4] = {{0, 1, 2, 3}, {4, 5, 6, 7},
                                                 {0, 1, 5, 4}, {2, 3, 7, 6},
                                                 {0, 3, 7, 4}, {1, 2, 6, 5}};
                  std::map<std::array<int, 4>, int> faceCount;
                  for (size_t e = 0; e < meshPreviewElemsTotal_; ++e)
                    for (int f = 0; f < 6; ++f) {
                      std::array<int, 4> q{
                          elNode(e, hexF[f][0]), elNode(e, hexF[f][1]),
                          elNode(e, hexF[f][2]), elNode(e, hexF[f][3])};
                      std::sort(q.begin(), q.end());
                      faceCount[q]++;
                    }
                  for (const auto &kv : faceCount)
                    if (kv.second == 1) {
                      addEdge(kv.first[0], kv.first[1]);
                      addEdge(kv.first[1], kv.first[2]);
                      addEdge(kv.first[2], kv.first[3]);
                      addEdge(kv.first[0], kv.first[3]);
                    }
                  meshPreviewElemsUsed_ = meshPreviewElemsTotal_;
                } else {
                  static const int fv[4][3] = {
                      {0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}};
                  std::map<std::array<int, 3>, int> faceCount;
                  for (size_t e = 0; e < meshPreviewElemsTotal_; ++e)
                    for (int f = 0; f < 4; ++f) {
                      std::array<int, 3> tri{elNode(e, fv[f][0]),
                                             elNode(e, fv[f][1]),
                                             elNode(e, fv[f][2])};
                      std::sort(tri.begin(), tri.end());
                      faceCount[tri]++;
                    }
                  for (const auto &kv : faceCount)
                    if (kv.second == 1) {
                      addEdge(kv.first[0], kv.first[1]);
                      addEdge(kv.first[1], kv.first[2]);
                      addEdge(kv.first[0], kv.first[2]);
                    }
                  meshPreviewElemsUsed_ = meshPreviewElemsTotal_;
                }
                meshPreviewEdgesTotal_ = edges.size();
                const size_t budgetStride =
                    budgetStrideFor(edges.size(), kPreviewSegmentBudget);
                auto pt = [&](int i, float out[3]) {
                  out[0] = (float)P[(size_t)i * 3 + 0].get<double>();
                  out[1] = (float)P[(size_t)i * 3 + 1].get<double>();
                  out[2] = (float)P[(size_t)i * 3 + 2].get<double>();
                };
                meshPreviewSegs_.reserve(
                    6 * ((edges.size() + budgetStride - 1) / budgetStride));
                for (size_t i = 0; i < edges.size(); i += budgetStride) {
                  float pa[3], pb[3];
                  pt(edges[i].first, pa);
                  pt(edges[i].second, pb);
                  meshPreviewSegs_.insert(
                      meshPreviewSegs_.end(),
                      {pa[0], pa[1], pa[2], pb[0], pb[1], pb[2]});
                  ++meshPreviewEdgesShown_;
                }
                if (!meshPreviewSegs_.empty())
                  bumpOverlayGeneration();
              }
              std::string msg = "Mesh: " + std::to_string(s->nNodes) +
                                " nodes, " + std::to_string(s->nElems) +
                                " elements";
              if (edgeRatio > 0.0) {
                char q[80];
                std::snprintf(q, sizeof(q), " | worst edge ratio %.2f",
                              edgeRatio);
                msg += q;
              }
              if (minVol > 0.0) {
                char q[80];
                std::snprintf(q, sizeof(q), " | min volume %.3g mm3", minVol);
                st.addLog(std::string("[sim] mesh quality: ") + q);
              }
              if (meshPreviewEdgesShown_ < meshPreviewEdgesTotal_ ||
                  meshPreviewCoarse_)
                msg += " | preview " +
                       groupedCount((uint64_t)meshPreviewEdgesShown_) + " of " +
                       groupedCount((uint64_t)meshPreviewEdgesTotal_) +
                       " edges" +
                       (meshPreviewCoarse_ ? " (coarse LOD)" : " (decimated)");
              st.toast(ui::ToastLevel::Info, msg);
            },
            180000);
      },
      60000);
}

bool SimManager::hasMeshPreview(AppState &st) const {
  if (st.leftPaneTab != AppState::LP_Simulation)
    return false;
  if (sel_ < 0 || sel_ >= (int)studies_.size())
    return false;
  return meshPreviewStudyId_ == studies_[sel_].id && !meshPreviewSegs_.empty();
}

// ---- honest presentation-budget / advisor disclosure --------------------------------------
// Both read the SELECTED study only, so a tab or study switch changes what they report without
// any extra bookkeeping. Empty string means "nothing to disclose"; callers stay silent then.

std::string SimManager::previewLodStatus() const {
  if (sel_ < 0 || sel_ >= (int)studies_.size())
    return {};
  const Study &s = studies_[sel_];
  std::string out;
  if (meshPreviewStudyId_ == s.id && meshPreviewEdgesTotal_ > 0 &&
      (meshPreviewEdgesShown_ < meshPreviewEdgesTotal_ || meshPreviewCoarse_)) {
    out = "Mesh preview: showing " +
          groupedCount((uint64_t)meshPreviewEdgesShown_) + " of " +
          groupedCount((uint64_t)meshPreviewEdgesTotal_) + " edges";
    if (meshPreviewCoarse_)
      out += " from " + groupedCount((uint64_t)meshPreviewElemsUsed_) + " of " +
             groupedCount((uint64_t)meshPreviewElemsTotal_) +
             " elements (coarse LOD)";
  }
  if (flowLinesBuiltFor_ == s.id && flowSegsTotal_ > 0 && flowSegStride_ > 1) {
    if (!out.empty())
      out += "  |  ";
    out += "Flow lines: showing " + groupedCount((uint64_t)flowSegsShown_) +
           " of " + groupedCount((uint64_t)flowSegsTotal_) + " segments (1 in " +
           std::to_string(flowSegStride_) + ")";
  }
  return out;
}

} // namespace ui
