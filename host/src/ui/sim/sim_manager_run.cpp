// SimManager run pipeline: solve dispatch, static/modal/thermal/contact/FRF prep, tick, job draining.
#include "sim_manager_internal.h"
#include "loose_note.h"
#include "vibration_limits.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <mutex>

#include "../../core/sim_client.h"
#include "sim/load_path.h"
#include "engine_backend.h" // engine::daemonMode — server-owned export paths
#include "util/managed_tools.h"

namespace ui {

// ---- bounded live histories -------------------------------------------------------------------
// The CFD progress stream emits one drag sample per solver iteration and a long OpenFOAM run has
// no iteration ceiling, so appending blindly grows the study forever. Keep at most kDragTraceCap
// samples by uniform power-of-two thinning: a sample is kept when its ARRIVAL index is a multiple
// of the current stride, and when the buffer fills we drop every second retained sample and double
// the stride — which keeps exactly the arrival indices that are multiples of the NEW stride, so the
// series stays uniformly sampled over the whole run rather than truncated to a window. Deterministic
// (no time or randomness) and the honest arrival count is retained in dragTraceTotal.
static constexpr size_t kDragTraceCap = 2048;

static void appendDragSample(Study &s, float v) {
  const uint64_t arrival = s.dragTraceTotal++;
  if (s.dragTraceStride > 1 && (arrival % s.dragTraceStride) != 0)
    return;
  s.dragTrace.push_back(v);
  if (s.dragTrace.size() < kDragTraceCap)
    return;
  size_t w = 0;
  for (size_t r = 0; r < s.dragTrace.size(); r += 2)
    s.dragTrace[w++] = s.dragTrace[r];
  s.dragTrace.resize(w);
  s.dragTraceStride *= 2;
}

// ---- optional core-advisor envelope ------------------------------------------------------------
// Parse the shared "advisor" object off a solver result. Absence is the norm and yields a default
// (present == false) record, which every consumer treats as "no advisor" — identical to the
// pre-advisor behaviour. Every field is read defensively: a partial envelope from an older core
// still parses, with unstated numerics left as NaN.
static SimAdvisor parseAdvisor(const nlohmann::json &res) {
  SimAdvisor a;
  if (!res.is_object())
    return a;
  auto it = res.find("advisor");
  if (it == res.end() || !it->is_object())
    return a;
  const nlohmann::json &j = *it;
  a.present = true;
  auto flag = [&](const char *k, bool dflt) {
    auto f = j.find(k);
    return (f != j.end() && f->is_boolean()) ? f->get<bool>() : dflt;
  };
  auto num = [&](const char *k) {
    double v = 0.0;
    return finiteNumber(j, k, v) ? v : SimAdvisor::kUnset;
  };
  auto str = [&](const char *k) {
    auto f = j.find(k);
    return (f != j.end() && f->is_string()) ? f->get<std::string>() : std::string();
  };
  a.available = flag("available", false);
  a.applied = flag("applied", false);
  a.vetoed = flag("vetoed", false);
  a.budgetRefusal = flag("budget_refusal", false);
  a.mesher = str("mesher");
  a.hRel = num("h_rel");
  {
    auto f = j.find("order");
    if (f != j.end() && f->is_number_integer())
      a.order = f->get<int>();
  }
  {
    auto f = j.find("adapt_passes");
    if (f != j.end() && f->is_number_integer())
      a.adaptPasses = f->get<int>();
  }
  a.etaTarget = num("eta_target");
  a.predictedDof = num("predicted_dof");
  a.predictedMeshMs = num("predicted_mesh_ms");
  a.predictedSolveMs = num("predicted_solve_ms");
  a.failureProb = num("failure_prob");
  a.oodDistance = num("ood_distance");
  a.modelRevision = str("model_revision");
  a.note = str("note");
  return a;
}

namespace {
// Only native-consumed keys cross the solver boundary. Ownership, paths, inline meshes and
// measured governor probes always belong to the export/job pipeline, never the editor.
void copyNativeKeys(nlohmann::json &to, const nlohmann::json &from,
                    std::initializer_list<const char *> keys) {
  if (!from.is_object())
    return;
  for (const char *key : keys)
    if (from.contains(key))
      to[key] = from[key];
}

// One heat load of a record, for the engine.
void heatLoad(nlohmann::json &item, const nlohmann::json &row) {
  const std::string type = row.value("type", std::string());
  const bool convection = type == "convection" || (type != "flux" && row.value("thermal_kind", 0) == 1);
  item["type"] = convection ? "convection" : "flux";
  if (convection) {
    item["h"] = row.contains("h") ? row["h"] : row.value("h_w_m2k", nlohmann::json(10.0));
    item["t_amb_c"] = row.contains("t_amb_c") ? row["t_amb_c"] : row.value("ambient_c", nlohmann::json(25.0));
  } else {
    item["magnitude"] = type == "flux" && row.contains("magnitude") ? row["magnitude"]
                                                                    : row.value("flux_w_m2", nlohmann::json(1000.0));
    copyNativeKeys(item, row, {"schedule"});
  }
}

// What a heat study's own page says about the material and the time.
nlohmann::json heatSettings(const Study &s) {
  nlohmann::json out = {{"material", {{"k_w_mk", s.thermK}, {"cp_j_kgk", s.thermCp}}}};
  if (const int mi = SimManager::materialIndexByKey(s.materialKey); mi >= 0)
    out["material"]["density_g_cm3"] = SimManager::materials()[mi].density_g_cm3;
  if (s.thermTransient && s.thermTEndS > 0) {
    out["transient"] = {{"t_end_s", s.thermTEndS}, {"t_init_c", s.thermTInitC}};
    if (s.thermDtS > 0) out["transient"]["dt_s"] = s.thermDtS;
  }
  return out;
}

// The keys that were written into the record count before those of the page.
void applyHeatRecord(nlohmann::json &study, const nlohmann::json &record) {
  const auto authored = record.find("material");
  const bool own = authored != record.end() && authored->is_object();
  for (const char *key : {"k_w_mk", "cp_j_kgk"})
    if (record.contains(key) && !(own && authored->contains(key))) study["material"][key] = record[key];
  if (own && authored->contains("conductivity_w_mk") && !authored->contains("k_w_mk"))
    study["material"]["k_w_mk"] = (*authored)["conductivity_w_mk"];
  if (record.contains("conductivity_w_mk")) study["material"]["k_w_mk"] = record["conductivity_w_mk"];
  if (record.contains("specific_heat_j_kgk")) study["material"]["cp_j_kgk"] = record["specific_heat_j_kgk"];
  copyNativeKeys(study, record, {"transient"});
}

bool nativeSourceCurrent(const AppState &st, const std::string &docId,
                         const std::string &geometryKey, std::uint64_t mutationGen) {
  if (st.docMirror.hasDoc() && st.docMirror.docId() == docId)
    return !(st.rebuildsInFlight > 0 && st.docMirror.mutationGen() != mutationGen) &&
           topology::geometryKey(st.docMirror.tree()) == geometryKey;
  for (const auto &tab : st.docTabs)
    if (tab.docId == docId)
      return !tab.meshCacheInvalidated && tab.session &&
             topology::geometryKey(tab.session->cachedMirror.tree()) == geometryKey;
  return false;
}

// Native facesets are terminal geometry, not nested document query objects.
nlohmann::json boundarySelector(const nlohmann::json &entry) {
  if (entry.is_object() && !entry.contains("points") && entry.contains("face"))
    return entry["face"];
  return entry;
}

void applyFacesetSettings(nlohmann::json &face, const nlohmann::json &entry) {
  copyNativeKeys(face, entry,
                 {"tol_mm", "perp_tol_mm", "face_normal", "surface", "temp_c", "dofs", "stiffness_n_mm"});
}

template <typename Fn>
void forEachBoundaryFaceset(const nlohmann::json &resolved, Fn &&fn) {
  if (resolved.is_object() && resolved.contains("facesets")) {
    for (const auto &face : resolved["facesets"])
      fn(face);
  } else {
    fn(resolved);
  }
}

std::string simExportPath(const std::string &docId,
                          const std::string &studyId,
                          std::uint64_t reservationToken, bool flow) {
  const std::string leaf =
      "sim_" + simPathSegment(docId) + "_" + simPathSegment(studyId) + "_" +
      std::to_string(reservationToken) + (flow ? ".stl" : ".step");
  // Relative paths are intentionally server-owned in daemon/WASM mode.
  return engine::daemonMode() ? leaf : appdataAppDir() + "/cache/" + leaf;
}

// The base motion of a vibration study as the user set it.
struct Shake {
  nlohmann::json direction; // one, or a list of those that follow each other
  double damping = 0.02, accelG = 1.0;
};
Shake shakeOf(const nlohmann::json &record) {
  Shake out;
  int picked = 2;
  if (const auto adv = record.find("adv"); adv != record.end() && adv->is_object()) {
    if (adv->contains("fr_dir") && (*adv)["fr_dir"].is_number_integer()) picked = (*adv)["fr_dir"].get<int>();
    finiteNumber(*adv, "fr_zeta", out.damping);
    finiteNumber(*adv, "fr_base_g", out.accelG);
  }
  out.direction = record.value("excitation_dir", nlohmann::json());
  if (const auto axes = vibration::axes(out.direction, picked); axes.size() == 1) out.direction = axes[0];
  else if (!axes.empty()) out.direction = axes; // the engine refuses what cannot be read
  return out;
}

} // namespace

// ---------------------------------------------------------------- run (ported
// from SimPanel)


// ---- progress stage labels (THE map; sim_manager.h) ---------------------------------------------
namespace {
// Meshing cell count in a worker progress line ("… 1921/1922 cells, …"); false when absent or
// the stage is not a meshing stage (the native probe block outlives its stage).
bool meshCells(const std::string &stage, const std::string &detail, long long &done,
               long long &total) {
  if (stage.rfind("mesh", 0) != 0)
    return false;
  const std::size_t cells = detail.find(" cells");
  if (cells == std::string::npos)
    return false;
  const std::size_t slash = detail.rfind('/', cells);
  if (slash == std::string::npos || slash == 0)
    return false;
  std::size_t b = slash;
  while (b > 0 && std::isdigit((unsigned char)detail[b - 1]))
    --b;
  if (b == slash || slash + 1 >= cells)
    return false;
  for (std::size_t i = slash + 1; i < cells; ++i)
    if (!std::isdigit((unsigned char)detail[i]))
      return false;
  done = std::strtoll(detail.c_str() + b, nullptr, 10);
  total = std::strtoll(detail.c_str() + slash + 1, nullptr, 10);
  return total > 0 && done >= 0;
}
} // namespace

std::string simStageLabel(const std::string &stage, const std::string &detail) {
  static const struct {
    const char *key, *label;
  } kStages[] = {
      {"voxelize", "Voxelizing"},
      {"mesh", "Meshing"},
      {"mesh.begin", "Meshing"},
      {"mesh_background_probe", "Meshing \xc2\xb7 density probe"},
      {"mesh_background_probe_complete", "Meshing \xc2\xb7 density probe done"},
      {"mesh_probe_skipped", "Meshing"},
      {"mesh_interface_band", "Meshing \xc2\xb7 interface band"},
      {"mesh_interface_band_extract", "Meshing \xc2\xb7 interface band"},
      {"mesh_interface_band_fill", "Meshing \xc2\xb7 filling interface band"},
      {"mesh_interface_band_refine", "Meshing \xc2\xb7 refining interface band"},
      {"mesh_interface_band_quality", "Meshing \xc2\xb7 checking element quality"},
      {"mesh_interface_band_complete", "Meshing \xc2\xb7 interface band done"},
      {"Starting", "Starting the solver"},
      {"setup", "Setting up"},
      {"cache.hit", "Loading the cached result"},
      {"assemble", "Assembling"},
      {"solve", "Solving"},
      {"solve.contact", "Solving \xc2\xb7 contact"},
      {"solve.transient", "Solving \xc2\xb7 time steps"},
      {"solve.complete", "Finishing the solve"},
      {"stream", "Streaming results"},
      {"post", "Post-processing"},
      {"topology.prepare", "Preparing the design domain"},
      {"topology.iteration", "Optimizing"},
      {"topology.reanalyze", "Checking the final design"},
      {"topology.reconstruct", "Rebuilding the geometry"},
      {"topology.artifacts", "Saving results"},
      {"contact.selector_preflight", "Checking contact faces"},
      {"contact.geometry_preflight", "Checking contact geometry"},
      {"contact.geometry_preflight_complete", "Contact geometry checked"},
      {"contact.geometry_refused", "Contact geometry refused"},
      {"contact.normal_cone_preflight", "Checking contact normals"},
      {"contact.interface_classification", "Classifying contact pairs"},
      {"pipe_flow_voxelize", "Voxelizing the pipe"},
      {"pipe_flow_solve", "Solving pipe flow"},
  };
  std::string label;
  for (const auto &k : kStages)
    if (stage == k.key) {
      label = k.label;
      break;
    }
  if (label.empty() && stage.rfind("mesh", 0) == 0) {
    label = "Meshing";
  } else if (label.empty()) {
    // Unknown id: humanize it ("foo_bar.baz" -> "Foo bar baz"), never show the raw token.
    label.reserve(stage.size());
    for (char ch : stage)
      label += (ch == '_' || ch == '.' || ch == '-') ? ' '
                                                     : (char)std::tolower((unsigned char)ch);
    if (!label.empty())
      label[0] = (char)std::toupper((unsigned char)label[0]);
  }
  long long done = 0, total = 0;
  if (meshCells(stage, detail, done, total))
    label = "Meshing \xc2\xb7 " + groupedCount((uint64_t)std::min(done, total)) + " of " +
            groupedCount((uint64_t)total) + " cells";
  return label;
}

float simStageFraction(const std::string &stage, const std::string &detail) {
  long long done = 0, total = 0;
  if (!meshCells(stage, detail, done, total))
    return -1.0f;
  return std::clamp((float)done / (float)total, 0.0f, 1.0f);
}

// Phase text while a run exports/prepares the model, before any solver job exists. The pane
// footer (runUi) and the status line show this SAME wording; once the solver job launches, the
// status bar's job chip and the footer both read the solver's own stage (simStageLabel), and
// this status line is cleared so no third, stale phase lingers.
static const char *const kSimPreparingStage = "Preparing model";
static const char *const kSimPreparingStatus = "Preparing model\xe2\x80\xa6";

// Footer stage line of one progress event: the iteration counter while iterating, else the
// shared stage label (legacy free text when the event names no stage).
static std::string stageDisplay(core::SimProgress ev) {
  if (ev.solves > 1) {
    const std::string which = "Solve " + std::to_string(ev.solve) + " of " + std::to_string(ev.solves);
    ev.solves = 0;
    const std::string stage = stageDisplay(std::move(ev));
    return stage.empty() ? which : which + " \xc2\xb7 " + stage;
  }
  if (ev.hasIteration && ev.stage == "solve.contact")
    return "Solving \xc2\xb7 contact step " + std::to_string(ev.iteration.index);
  if (ev.hasIteration) {
    std::string s = "Iteration " + std::to_string(ev.iteration.index);
    if (ev.iteration.maxIterations > 0)
      s += " of " + std::to_string(ev.iteration.maxIterations);
    return s;
  }
  if (ev.stage.empty())
    return ev.text;
  return simStageLabel(ev.stage, ev.text);
}

std::string SimManager::runBlockerFor(AppState &st, const Study &s) const {
  std::string why;
  if (!st.docMirror.hasDoc())
    return "Open a part or assembly.";
  if (!hasSimulationGeometry(st))
    return "Model a solid body to simulate.";
  if (s.type == StudyType::Motion &&
      activeMechanicalDocumentKind(st) != CommandDocKind::Assembly)
    return "Open an assembly to run Motion.";
  if (s.type == StudyType::Motion && !motionJointsReady(s, st.docMirror.tree(), why))
    return why;
  if (s.type == StudyType::Motion) {
    why = motionGeometryBlocker(st);
    if (!why.empty())
      return why;
  }
  if (!studyReady(s, why))
    return why;
  if (s.type == StudyType::Topology && !topologyReady(st, s, why))
    return why;
#ifdef __EMSCRIPTEN__
  if (isFlowFamily(s.type) || s.type == StudyType::FreqResponse)
    return "Not available in the web version yet.";
#endif
  if (s.type != StudyType::Motion && !st.simClient)
    return "Start the simulation backend.";
  if (s.type == StudyType::Thermal) {
    if (!thermalCfdCapabilityKnown_)
      return "Checking flow solver availability\xe2\x80\xa6";
    if (!thermalCfdCapabilityAvailable_)
      return "Use Thermal FEA: Thermal CFD is unavailable with this backend.";
  } else if (isFlowFamily(s.type) && s.flowSolver == 1) {
    if (s.flowThermal)
      return "Turn heat transfer off: this panel runs OpenFOAM for airflow only.";
    const std::string missing = openfoamBlocker();
    if (!missing.empty())
      return missing;
  }
  if (s.type == StudyType::FreqResponse) {
    if (capsStatus_ == 0)
      return "Checking solver availability\xe2\x80\xa6";
    if (capsStatus_ < 0)
      return "Chudware could not check its simulation parts. It tries again by itself.";
    const auto it = caps_.find("freq_response");
    if (it == caps_.end() || !it->is_object() || !it->value("available", false))
      return chudware::platform::builtInNotLoaded("The frequency response solver");
  }
  // Solver availability last: setup problems are the user's to fix first.
  if (running_ || advRunning_ || prepInFlight_ || motionRun_)
    return "Wait: a study in this document is running.";
  if (st.simClient && st.simClient->busy()) {
    auto &job = st.simClient->job();
    if (job.running.load() && !job.ownerDocId.empty() && job.ownerDocId != lastDocId_) {
      std::string other = "another document";
      for (const auto &tab : st.docTabs)
        if (tab.docId == job.ownerDocId && !tab.title.empty()) {
          other = tab.title;
          break;
        }
      return "Wait, or cancel the run in " + other + ".";
    }
    return "Wait: another document is preparing a run.";
  }
  return {};
}

std::string SimManager::runBlocker(const Study &s) const {
  if (!appSt_)
    return "The simulation workspace is still starting.";
  return runBlockerFor(*appSt_, s);
}

SimRunUi SimManager::runUi() const {
  SimRunUi r;
  const double elapsed = runStartTime_ >= 0.0 ? ImGui::GetTime() - runStartTime_ : -1.0;
  core::SimClient *sim = appSt_ ? appSt_->simClient : nullptr;
  if (running_) {
    r.running = true;
    r.studyId = runningStudyId_;
    r.elapsed = elapsed;
    if (prepInFlight_) {
      const bool topoPrep = staticModalPrep_ && staticModalPrep_->type == StudyType::Topology;
      r.stage = topoPrep ? "Preparing design domain" : kSimPreparingStage;
      r.cancellable = topoPrep;
      if (!topoPrep)
        r.cancelBlocker = "the model is still being prepared. Cancel works once the solver "
                          "starts.";
      return r;
    }
    const bool jobRunning = sim && sim->job().running.load();
    // Before the first progress event, read the solver's current stage exactly as the status
    // bar's job chip does, so the footer never says "Solving" while the chip says "Starting".
    if (!runStageText_.empty())
      r.stage = runStageText_;
    else if (jobRunning)
      r.stage = simStageLabel(sim->stage(), sim->recentLog());
    else
      r.stage = "Loading the result";
    if (runPct_ > 0)
      r.progress = std::min(1.0f, runPct_ / 100.0f);
    r.cancellable = jobRunning;
    r.cancelRequested = jobRunning && sim->cancelRequested();
    if (!jobRunning)
      r.cancelBlocker = "The solve has finished; loading the result.";
    if (!r.cancelRequested && r.progress >= 0.02f && r.progress < 1.0f &&
        elapsed > 0.0) {
      const auto study = std::find_if(studies_.begin(), studies_.end(),
                                     [&](const Study &s) { return s.id == r.studyId; });
      if (study != studies_.end() && isFlowFamily(study->type)) {
        const double remaining = elapsed * (1.0 - r.progress) / r.progress;
        r.stage += " \xc2\xb7 about " + kit::fmtDuration(remaining) + " remaining";
      }
    }
    return r;
  }
  if (advRunning_) {
    r.running = true;
    r.studyId = advRunningStudyId_;
    r.stage = advStage_.empty() ? std::string("Solving") : advStage_;
    r.elapsed = elapsed;
    r.cancelBlocker = "This worker solve has no cancellation route; it finishes in the "
                      "background.";
    return r;
  }
  if (motionRun_) {
    r.running = true;
    r.elapsed = elapsed;
    r.cancellable = true;
    for (const auto &s : studies_)
      if (s.motionRunning) {
        r.studyId = s.id;
        r.stage = s.summary.empty() ? std::string("Sampling motion") : s.summary;
        return r;
      }
    // Discarded: the native solve still finishes in the background; its result is dropped.
    r.studyId = motionDiscardStudyId_;
    r.stage = "Discarding the pending result";
    r.cancelRequested = true;
  }
  return r;
}

void SimManager::requestCancel(AppState &st) {
  appSt_ = &st;
  const SimRunUi r = runUi();
  if (!r.running || !r.cancellable || r.cancelRequested)
    return;
  if (running_ && prepInFlight_) {
    cancelTopologyPrep(st);
    return;
  }
  if (running_ && st.simClient && st.simClient->job().running.load()) {
    st.simClient->cancel();
    st.status = "Cancelling: waiting for a solver checkpoint";
    st.statusKind = 1;
    return;
  }
  if (motionRun_) {
    for (auto &s : studies_)
      if (s.motionRunning) {
        motionDiscardStudyId_ = s.id;
        invalidateMotion(s);
        st.status = "Motion result discarded; the native solve finishes in the background";
        st.statusKind = 1;
        return;
      }
  }
}

void SimManager::syncStudies(AppState &st) {
  // A study panel needs a valid selection (a refresh or delete may have dropped it).
  if (panelOpen_ && (sel_ < 0 || sel_ >= (int)studies_.size()))
    panelOpen_ = false;
  // Studies mirror the ONE part material (doc.material.key); flow/thermal-CFD never read it and
  // topology owns its own material record.
  for (auto &s : studies_)
    resolveStudyMaterialFromDoc(st, s);
}

std::string SimManager::openfoamBlocker() const {
  if (capsStatus_ == 0)
    return "Checking flow solver availability\xe2\x80\xa6";
  const auto it = caps_.find("openfoam");
  if (capsStatus_ < 0 || it == caps_.end() || !it->is_object())
    return "Solver check failed; restart the worker.";
  return it->value("available", false) ? std::string()
                                       : it->value("hint", std::string("OpenFOAM is unavailable."));
}

void SimManager::takeOpenfoamOffer(AppState &st) {
  Study &s = studies_[sel_];
  s.flowSolver = 1;
  persist(st, s);
  s.summary = "Starting OpenFOAM\xe2\x80\xa6";
  st.status = s.summary;
  st.statusKind = 0;
  openfoamOfferFor_.clear();
  openfoamStartFor_ = {st.docMirror.docId(), s.id}; // tick() runs it once the choice is saved
}

void SimManager::startOpenfoamWhenSaved(AppState &st) {
  if (openfoamStartFor_.second.empty())
    return;
  const auto key = openfoamStartFor_;
  const auto it = std::find_if(studies_.begin(), studies_.end(),
                               [&](const Study &s) { return s.id == key.second; });
  if (key.first != st.docMirror.docId() || it == studies_.end()) {
    openfoamStartFor_ = {};
    return;
  }
  // The engine refuses a run while the edit is on its way.
  if (pendingStudyEdits_.count(key) || st.rpc.interactionBusy())
    return;
  openfoamStartFor_ = {};
  Study &s = *it;
  std::string why;
  if (unsavedStudyEdits_.count(key) || s.flowSolver != 1)
    why = "the choice of solver could not be saved. Run again.";
  else if ((why = runBlockerFor(st, s)).empty()) {
    run(st, s);
    if (!prepInFlight_ && !running_)
      why = "the simulation backend did not take it. Run again.";
  }
  if (why.empty())
    return;
  s.summary = "OpenFOAM did not start: " + why;
  st.status = s.summary;
  st.statusKind = 2;
  st.addLog("[sim] " + s.summary);
}

void SimManager::run(AppState &st, Study &s) {
  appSt_ = &st;
  openfoamOfferFor_.clear();
  // Always re-seed material from the part so a FeatureManager / Mass Props
  // change is honored.
  resolveStudyMaterialFromDoc(st, s);
  auto block = [&](const std::string &why) {
    st.addLog("[sim] run blocked: " + why);
    st.toast(ui::ToastLevel::Warn, why);
  };
  if (s.type == StudyType::FreqResponse && capsStatus_ == 0)
    probeCaps(st);
  const std::string why = runBlockerFor(st, s);
  if (!why.empty()) {
    block(why);
    return;
  }
  if (s.type != StudyType::Motion && st.rpc.interactionBusy()) {
    block("The engine is busy with another request; run again in a moment.");
    return;
  }
  if (s.type == StudyType::Motion)
    runMotion(st, s);
  else if (isFlowFamily(s.type))
    runFlow(st, s);
  else if (s.type == StudyType::Fatigue)
    runFatigue(st, s);
  else if (s.type == StudyType::ThermalFea)
    runThermalFea(st, s);
  else if (s.type == StudyType::FreqResponse)
    runFreqResponse(st, s);
  else if (s.type == StudyType::Topology)
    runTopology(st, s);
  else
    runStaticOrModal(st, s);
}

void SimManager::runFatigue(AppState &st, Study &s) {
  if (!st.simClient || !st.docMirror.hasDoc())
    return;
  auto prep = std::make_shared<StaticModalPrep>();
  prep->type = s.type;
  const int mi = materialIndexByKey(s.materialKey);
  double matSut = 0, matSe = 0, matSy = 0;
  if (mi >= 0) {
    const auto &m = materials()[mi];
    matSut = m.ultimate_mpa;
    matSe = m.endurance_mpa;
    matSy = m.yield_mpa;
    prep->material = {{"E_mpa", m.E_mpa},
                      {"nu", m.nu},
                      {"density_g_cm3", m.density_g_cm3},
                      {"yield_mpa", m.yield_mpa},
                      {"ultimate_mpa", m.ultimate_mpa},
                      {"endurance_mpa", m.endurance_mpa}};
  }
  const auto record = studyToJson(s);
  if (record.contains("material") && record["material"].is_object()) {
    prep->material.update(record["material"]);
    finiteNumber(prep->material, "ultimate_mpa", matSut);
    finiteNumber(prep->material, "endurance_mpa", matSe);
    finiteNumber(prep->material, "yield_mpa", matSy);
  }
  double sutUsed = s.fatigueSut > 0 ? s.fatigueSut : matSut;
  if (record.contains("fatigue"))
    finiteNumber(record["fatigue"], "ultimate_mpa", sutUsed);
  if (sutUsed <= 0) {
    st.toast(ui::ToastLevel::Warn, "Set an ultimate strength (Sut) for this "
                                   "material before a fatigue run");
    st.addLog("[sim] fatigue: material has no ultimate strength (Sut)");
    return;
  }
  const double seBaseV = seBase(s, matSe, sutUsed);
  const double ka = marin_ka(sutUsed, s.fatigueSurface),
               kb = marin_kb(s.fatigueSizeMm, s.fatigueLoadCase),
               kc = marin_kc(s.fatigueLoadCase), kd = marin_kd(s.fatigueTempC);
  float lmin, lmax;
  fatigueLoadFactors(s, lmin, lmax);
  prep->fatigue = {{"lmin", lmin},
                   {"lmax", lmax},
                   {"se_corrected_mpa", ka * kb * kc * kd * seBaseV},
                   {"se_base_mpa", seBaseV},
                   {"ultimate_mpa", sutUsed},
                   {"yield_mpa", matSy},
                   {"theory", kTheoryKeys[s.fatigueMethod < 0 || s.fatigueMethod > 4 ? 0 : s.fatigueMethod]},
                   {"reliability_factor", reliability_ke(s.fatigueReliability)},
                   {"marin", {{"ka", ka}, {"kb", kb}, {"kc", kc}, {"kd", kd}}}};
  // The ends of the cycle in the record count for a cycle given by its ends. With any other load type they can
  // be left over from the one before it.
  if (s.fatigueLoadType == 3 && record.contains("fatigue"))
    copyNativeKeys(prep->fatigue, record["fatigue"], {"lmin", "lmax"});
  beginExportPrep(st, s, prep);
}

void SimManager::runStaticOrModal(AppState &st, Study &s) {
  if (!st.simClient)
    return;
  if (!st.docMirror.hasDoc()) {
    st.addLog("[sim] no document to analyse");
    return;
  }

  auto prep = std::make_shared<StaticModalPrep>();
  prep->type = s.type;
  prep->nModes = s.nModes;


  const int materialIndex = materialIndexByKey(s.materialKey);
  if (materialIndex >= 0) {
    const auto &material = materials()[materialIndex];
    prep->material = {{"E_mpa", material.E_mpa},
                      {"nu", material.nu},
                      {"density_g_cm3", material.density_g_cm3},
                      {"yield_mpa", material.yield_mpa}};
    // Whether a shaken part cracks after some time. Zero means the library does not know it.
    if (s.type == StudyType::FreqResponse && material.ultimate_mpa > 0.0 && material.endurance_mpa > 0.0) {
      prep->material["ultimate_mpa"] = material.ultimate_mpa;
      prep->material["endurance_mpa"] = material.endurance_mpa;
    }
  }

  beginExportPrep(st, s, prep);
}

// Adds the faces that a heat study heats and cools to those that the run looks up. Returns what is wrong, or "".
std::string SimManager::gatherHeat(const Study &s, StaticModalPrep &prep) const {
  using Heat = StaticModalPrep::Load::Heat;
  prep.heatAlpha = growthOf(s) * 1e-6;
  const auto add = [&](const nlohmann::json &row, Heat kind, double temperature) {
    StaticModalPrep::Load load;
    load.definition = row.is_object() ? row : nlohmann::json::object();
    load.heat = kind;
    if (kind == Heat::Held && !load.definition.contains("temp_c")) load.definition["temp_c"] = temperature;
    const auto faces = load.definition.find("faces");
    if (faces != load.definition.end() && faces->is_array())
      for (const auto &face : *faces) load.selectors.push_back(boundarySelector(face));
    else if (faces != load.definition.end()) load.selectors.push_back(boundarySelector(*faces));
    else if (load.definition.contains("face")) load.selectors.push_back(load.definition["face"]);
    else load.selectors.push_back(boundarySelector(row));
    load.resolved.resize(load.selectors.size());
    prep.loads.push_back(std::move(load));
  };
  const auto rows = [](const nlohmann::json &from, const char *key) {
    return from.contains(key) && from[key].is_array() ? from[key] : nlohmann::json::array();
  };
  if (s.heat == Study::Heat::FromStudy) {
    const auto source = std::find_if(studies_.begin(), studies_.end(), [&](const Study &other) {
      return other.id == s.heatStudy && other.type == StudyType::ThermalFea;
    });
    if (source == studies_.end()) return "The heat study that gives the temperatures is gone. Pick another one under Heat.";
    const nlohmann::json record = studyToJson(*source);
    prep.heat = heatSettings(*source);
    applyHeatRecord(prep.heat, record);
    for (const auto &row : rows(record, "fixtures")) add(row, Heat::Held, source->thermFixTempC);
    for (const auto &row : rows(record, "loads")) add(row, Heat::Load, 0.0);
  } else if (s.heat == Study::Heat::Given) {
    Study page;
    page.materialKey = s.materialKey;
    prep.heat = heatSettings(page);
    if (!s.heatFaces.contains("conductivity_w_mk"))
      return "This study does not say how well the part conducts heat. Pick a heat study under Heat instead.";
    applyHeatRecord(prep.heat, s.heatFaces);
    for (const char *list : {"hot_faces", "cold_faces"})
      for (const auto &row : rows(s.heatFaces, list)) {
        double temperature = 0.0;
        if (!finiteNumber(row, "temperature", temperature)) return "A heated face of this study has no temperature.";
        add(row, Heat::Held, temperature);
      }
    for (auto row : rows(s.heatFaces, "loads")) {
      if (!row.is_object()) return "A heat load of this study could not be read.";
      if (!row.contains("type")) row["type"] = row.contains("h_w_m2k") ? "convection" : "flux";
      add(row, Heat::Load, 0.0);
    }
  }
  return "";
}

void SimManager::beginExportPrep(
    AppState &st, Study &s, const std::shared_ptr<StaticModalPrep> &prep) {
  const std::string docId = st.docMirror.docId();
  if (!isFlowFamily(s.type) && s.type != StudyType::Topology) {
    prep->canonical = studyToJson(s);
    for (const char *key : {"fixtures", "loads", "masses"})
      if (prep->canonical.contains(key) && !prep->canonical[key].is_array()) {
        st.toast(ui::ToastLevel::Error, "Simulation boundaries must be arrays.");
        return;
      }
    if (prep->canonical.contains("loads"))
      for (const auto &row : prep->canonical["loads"]) {
        if (!row.is_object()) {
          st.toast(ui::ToastLevel::Error, "Every simulation load must be an object.");
          return;
        }
        const auto type = row.find("type");
        if (type != row.end() &&
            (!type->is_string() ||
             (*type != "force" && *type != "pressure" &&
              !(s.type == StudyType::ThermalFea && (*type == "flux" || *type == "convection"))))) {
          st.toast(ui::ToastLevel::Error, "This load type is not supported by the selected solver.");
          return;
        }
      }
  }
  std::uint64_t reservationToken = 0;
  if (prepInFlight_ ||
      !st.simClient->tryReserve(docId, reservationToken)) {
    st.toast(ui::ToastLevel::Info, "A simulation is already in progress");
    return;
  }
  lastDocId_ = docId;
  prep->sim = st.simClient;
  prep->reservationToken = reservationToken;
  prep->docId = docId;
  prep->studyId = s.id;
  prep->requestedStepPath =
      simExportPath(docId, s.id, reservationToken, isFlowFamily(s.type));
  prep->meshOptions.meshFineness = s.meshFineness;
  prep->meshOptions.meshTargetMm = s.meshTargetMm;
  prep->meshOptions.meshMinMm = s.meshMinMm;
  prep->meshOptions.learnedAdvisor = s.learnedAdvisor;
  prep->meshOptions.advisorMaxDof = s.advisorMaxDof;
  prep->meshOptions.adaptEnabled = s.adaptEnabled;
  prep->meshOptions.adaptMaxPasses = s.adaptMaxPasses;
  prep->meshOptions.adaptEtaTarget = s.adaptEtaTarget;
  prep->meshOptions.meshOrder = s.meshOrder;
  std::string noHeat;
  if (!isFlowFamily(s.type) && s.type != StudyType::Topology) {
    prep->sourceGeometryKey = topologyGeometryKey(st);
    prep->sourceMutationGen = st.docMirror.mutationGen();
    // Rebuild ONLY from the frozen merged rows: a reordered load carries its own raw keys.
    prep->fixtureSelectors.clear();
    prep->fixtureDefinitions.clear();
    if (prep->canonical.contains("fixtures") && prep->canonical["fixtures"].is_array())
      for (const auto &fixture : prep->canonical["fixtures"]) {
        prep->fixtureSelectors.push_back(boundarySelector(fixture));
        prep->fixtureDefinitions.push_back(fixture);
      }
    prep->fixtures.resize(prep->fixtureSelectors.size());
    prep->loads.clear();
    const auto gather = [&](const char *list, bool mass) {
      if (!prep->canonical.contains(list) || !prep->canonical[list].is_array()) return;
      for (const auto &row : prep->canonical[list]) {
        StaticModalPrep::Load load;
        load.definition = row;
        load.mass = mass;
        if (row.is_object()) {
          const auto faces = row.find("faces");
          if (faces != row.end()) {
            if (faces->is_array())
              for (const auto &face : *faces)
                load.selectors.push_back(boundarySelector(face));
            else
              load.selectors.push_back(boundarySelector(*faces));
          } else if (row.contains("face")) {
            load.selectors.push_back(row["face"]);
          }
        }
        load.resolved.resize(load.selectors.size());
        prep->loads.push_back(std::move(load));
      }
    };
    gather("loads", false);
    if (takesWeight(s.type)) gather("masses", true);
    if (heated(s)) noHeat = gatherHeat(s, *prep);
  }
  staticModalPrep_ = prep;
  prepInFlight_ = true;
  dropSavedResult(s);
  persist(st, docId, s);
  clearMeshPreview();
  resultShown_ = false;
  shownStudyId_.clear();
  running_ = true;
  runningStudy_ = sel_;
  runningStudyId_ = s.id;
  st.status = kSimPreparingStatus;
  st.statusKind = 0;
  if (!noHeat.empty()) {
    failStaticModalPrep(st, prep, noHeat);
    return;
  }

  st.rpc.call(
      "doc_export_step",
      {{"doc_id", docId}, {"path", prep->requestedStepPath}},
      [this, &st, prep](const core::RpcResult &result) {
        if (staticModalPrep_ != prep || !prepInFlight_)
          return;
        if (!simDocOpen(st, prep->docId)) {
          failStaticModalPrep(st, prep,
                              "Simulation cancelled: source document was closed");
          return;
        }
        if (!result.ok || !result.result.is_object() ||
            result.result.contains("code") ||
            !simJsonBool(result.result, "ok", true)) {
          failStaticModalPrep(st, prep, "Simulation: export failed");
          return;
        }
        const auto pathIt = result.result.find("path");
        if (pathIt != result.result.end() && !pathIt->is_string()) {
          failStaticModalPrep(st, prep,
                              "Simulation: export returned an invalid path");
          return;
        }
        prep->resolvedStepPath =
            pathIt == result.result.end()
                ? prep->requestedStepPath
                : pathIt->get<std::string>();
        if (prep->resolvedStepPath.empty()) {
          failStaticModalPrep(st, prep,
                              "Simulation: export returned no path");
          return;
        }

        prep->facesRemaining = prep->fixtureSelectors.size();
        for (const auto &load : prep->loads)
          prep->facesRemaining += load.selectors.size();
        prep->facesRemaining += prep->topoSelectors.size();
        if (prep->facesRemaining == 0) {
          finishStaticModalPrep(st, prep);
          return;
        }

        auto queueFace = [this, &st, prep](const nlohmann::json &selector,
                                          nlohmann::json *destination) {
          if (staticModalPrep_ != prep || !prepInFlight_)
            return;
          nlohmann::json clean = selector;
          if (clean.is_object())
            clean.erase("_pick");
          if (clean.is_object() && clean.contains("facesets")) {
            const auto &sets = clean["facesets"];
            bool valid = sets.is_array() && !sets.empty();
            for (const char *key : {"points", "tol_mm", "perp_tol_mm",
                                   "face_normal", "surface"})
              valid = valid && !clean.contains(key);
            if (valid)
              for (const auto &face : sets)
                valid = valid && face.is_object() && face.contains("points") &&
                        !face.contains("facesets");
            if (!valid) {
              failStaticModalPrep(
                  st, prep, "Compound simulation boundaries need terminal facesets "
                            "without compound-level geometry hints.");
              return;
            }
            *destination = std::move(clean);
            if (--prep->facesRemaining == 0)
              finishStaticModalPrep(st, prep);
            return;
          }
          if (clean.is_object() && clean.contains("points")) {
            *destination = std::move(clean);
            if (--prep->facesRemaining == 0)
              finishStaticModalPrep(st, prep);
            return;
          }
          if (clean.is_object() && clean.value("kind", std::string()) == "face") {
            st.rpc.call(
                "doc_face_points",
                {{"doc_id", prep->docId}, {"selector", std::move(clean)}},
                [this, &st, prep, destination](const core::RpcResult &faceResult) {
                  prepFaceResult(st, prep, faceResult, *destination);
                },
                30000);
            return;
          }

          auto queryFaces = [this, &st, prep, destination](
                                nlohmann::json query, std::string sid = std::string()) {
            if (staticModalPrep_ != prep || !prepInFlight_)
              return;
            st.rpc.call(
                "doc_query", {{"doc_id", prep->docId}, {"query", std::move(query)}},
                [this, &st, prep, destination, sid = std::move(sid)](
                    const core::RpcResult &queryResult) {
                  if (staticModalPrep_ != prep || !prepInFlight_)
                    return;
                  nlohmann::json matches = nlohmann::json::array();
                  if (queryResult.ok && queryResult.result.is_object() &&
                      !queryResult.result.contains("code") &&
                      simJsonBool(queryResult.result, "ok", true) &&
                      queryResult.result.contains("matches") &&
                      queryResult.result["matches"].is_array())
                    for (const auto &match : queryResult.result["matches"]) {
                      if (!match.is_object() || match.value("kind", std::string()) != "face")
                        continue;
                      if (!sid.empty()) {
                        const auto liveSid = match.find("sid");
                        if (liveSid == match.end() || !liveSid->is_string())
                          continue;
                        const auto &value = liveSid->get_ref<const std::string &>();
                        if (sid.size() != value.size() ||
                            !std::equal(sid.begin(), sid.end(), value.begin(),
                                        [](unsigned char a, unsigned char b) {
                                          return std::tolower(a) == std::tolower(b);
                                        }))
                          continue;
                      }
                      matches.push_back(match);
                    }
                  if (matches.empty()) {
                    failStaticModalPrep(
                        st, prep, "Simulation boundary query did not resolve any faces (" +
                                      simJsonText(queryResult.result, "message", "error",
                                                  queryResult.err.empty() ? "no matching face"
                                                                          : queryResult.err) +
                                      ")");
                    return;
                  }
                  if (matches.size() == 1) {
                    st.rpc.call(
                        "doc_face_points",
                        {{"doc_id", prep->docId}, {"selector", std::move(matches[0])}},
                        [this, &st, prep, destination](const core::RpcResult &faceResult) {
                          prepFaceResult(st, prep, faceResult, *destination);
                        },
                        30000);
                    return;
                  }
                  // The outer vectors stay fixed throughout preparation. Allocate all child
                  // slots before scheduling callbacks, then capture only the stable parent
                  // plus index: no pointer/reference can dangle as a query expands.
                  *destination = {{"facesets", nlohmann::json::array()}};
                  auto &sets = (*destination)["facesets"];
                  for (std::size_t i = 0; i < matches.size(); ++i)
                    sets.push_back(nullptr);
                  prep->facesRemaining += matches.size() - 1;
                  for (std::size_t i = 0; i < matches.size(); ++i)
                    st.rpc.call(
                        "doc_face_points",
                        {{"doc_id", prep->docId}, {"selector", std::move(matches[i])}},
                        [this, &st, prep, destination, i](const core::RpcResult &faceResult) {
                          if (staticModalPrep_ != prep || !prepInFlight_)
                            return;
                          prepFaceResult(st, prep, faceResult, (*destination)["facesets"][i]);
                        },
                        30000);
                },
                30000);
          };
          if (clean.is_object()) {
            if (clean.contains("sid") && clean["sid"].is_string() &&
                !clean.contains("of"))
              queryFaces({{"of", "face"}}, clean["sid"].get<std::string>());
            else
              queryFaces(std::move(clean));
          } else if (clean.is_string()) {
            // This method carries no document id and no native RPC prefix. Python only
            // parses the canonical grammar; doc_query/doc_face_points use our own engine.
            st.rpc.call(
                "worker_normalize_face_query", {{"query", std::move(clean)}},
                [this, &st, prep, queryFaces](const core::RpcResult &normalized) {
                  if (staticModalPrep_ != prep || !prepInFlight_)
                    return;
                  if (!normalized.ok || !normalized.result.is_object() ||
                      normalized.result.contains("code") ||
                      !normalized.result.contains("query") ||
                      !normalized.result["query"].is_object()) {
                    failStaticModalPrep(
                        st, prep, "Simulation boundary query could not be read (" +
                                      simJsonText(normalized.result, "message", "error",
                                                  normalized.err.empty() ? "invalid query"
                                                                         : normalized.err) +
                                      ")");
                    return;
                  }
                  queryFaces(normalized.result["query"],
                             normalized.result.value("sid", std::string()));
                },
                30000);
          } else {
            failStaticModalPrep(st, prep,
                                "Simulation boundaries need a face selector or query.");
          }
        };
        for (std::size_t i = 0; i < prep->fixtureSelectors.size(); ++i)
          queueFace(prep->fixtureSelectors[i], &prep->fixtures[i]);
        for (auto &load : prep->loads)
          for (std::size_t i = 0; i < load.selectors.size(); ++i)
            queueFace(load.selectors[i], &load.resolved[i]);
        for (std::size_t i = 0; i < prep->topoSelectors.size(); ++i)
          queueFace(prep->topoSelectors[i], &prep->topoResolved[i]);
      },
      60000);
}

void SimManager::failStaticModalPrep(
    AppState &st, const std::shared_ptr<StaticModalPrep> &prep,
    const std::string &message) {
  if (staticModalPrep_ != prep)
    return;
  if (prep->reservationToken != 0) {
    prep->sim->releaseReservation(prep->reservationToken);
    prep->reservationToken = 0;
  }
  prepInFlight_ = false;
  running_ = false;
  runningStudy_ = -1;
  runningStudyId_.clear();
  const bool topo = prep->type == StudyType::Topology;
  const bool cancelled = topo && message.rfind("Topology run cancelled", 0) == 0;
  if (topo)
    topoRunMeta_ = TopoRunMeta{};
  for (auto &study : studies_) {
    if (study.id != prep->studyId)
      continue;
    if (topo) {
      // Retained runs are untouched; only the transient status reports the refusal.
      study.hasResult = study.topo.contains("runs") && study.topo["runs"].is_array() &&
                        !study.topo["runs"].empty();
      study.topoStatus = message;
      study.topoStatusKind = cancelled ? 1 : 2;
      break;
    }
    study.hasResult = false;
    study.summary = message;
    persist(st, prep->docId, study);
    break;
  }
  st.addLog((topo ? "[topology] " : "[sim] ") + message);
  if (simOriginActive(st, this, prep->docId)) {
    st.status = message;
    st.statusKind = cancelled ? 1 : 2;
    st.toast(cancelled ? ui::ToastLevel::Info : ui::ToastLevel::Error, message);
  }
  staticModalPrep_.reset();
}

bool SimManager::prepFaceResult(
    AppState &st, const std::shared_ptr<StaticModalPrep> &prep,
    const core::RpcResult &result, nlohmann::json &destination) {
  if (staticModalPrep_ != prep || !prepInFlight_)
    return false;
  if (!result.ok || !result.result.is_object() ||
      result.result.contains("code") ||
      !simJsonBool(result.result, "ok", true) ||
      !result.result.contains("points") ||
      !result.result["points"].is_array() ||
      result.result["points"].empty()) {
    const std::string detail =
        result.result.is_object()
            ? simJsonText(result.result, "message", "error",
                          "face no longer resolves")
            : (result.err.empty() ? std::string("face no longer resolves")
                                  : result.err);
    failStaticModalPrep(
        st, prep,
        "One or more selected faces no longer resolve; reselect them (" +
            detail + ")");
    return false;
  }
  destination = result.result;
  if (--prep->facesRemaining == 0)
    finishStaticModalPrep(st, prep);
  return true;
}

void SimManager::finishStaticModalPrep(
    AppState &st, const std::shared_ptr<StaticModalPrep> &prep) {
  if (staticModalPrep_ != prep || !prepInFlight_)
    return;
  if (!simDocOpen(st, prep->docId)) {
    failStaticModalPrep(st, prep,
                        "Simulation cancelled: source document was closed");
    return;
  }
  if (!isFlowFamily(prep->type) && prep->type != StudyType::Topology &&
      !nativeSourceCurrent(st, prep->docId, prep->sourceGeometryKey,
                           prep->sourceMutationGen)) {
    failStaticModalPrep(st, prep,
                        "Simulation stopped: the part changed during preparation. Run again.");
    return;
  }
  if (prep->type == StudyType::Topology) {
    // The design domain was exported at Run; refuse if the part changed while faces resolved
    // (the selections would describe other geometry than the exported STEP).
    if (st.docMirror.hasDoc() && st.docMirror.docId() == prep->docId &&
        !prep->topoGeometryKey.empty() && topologyGeometryKey(st) != prep->topoGeometryKey) {
      failStaticModalPrep(st, prep,
                          "Topology run stopped: the part changed during preparation. Run "
                          "again.");
      return;
    }
    std::map<std::string, nlohmann::json> resolved;
    for (std::size_t i = 0; i < prep->topoSelectors.size(); ++i)
      resolved[topology::selectorKey(prep->topoSelectors[i])] = prep->topoResolved[i];
    nlohmann::json envelope;
    std::string error;
    if (!topology::buildRunEnvelope(prep->topoStudy, resolved, prep->resolvedStepPath,
                                    prep->topoMaterial, envelope, error)) {
      failStaticModalPrep(st, prep, "Topology run refused: " + error);
      return;
    }
    // In-process engine: a per-run directory under the app data dir (unique run id; the
    // surface writer creates files exclusively). In daemon mode the server owns the path.
    if (!engine::daemonMode() && !topoRunMeta_.runId.empty())
      envelope["topology"]["result_dir"] =
          appdataAppDir() + "/topology/" + simPathSegment(prep->docId) + "_" +
          simPathSegment(prep->studyId) + "/" + simPathSegment(topoRunMeta_.runId);
    std::string note;
    const std::uint64_t token = prep->reservationToken;
    const bool launched = prep->sim->launch("sim_run_topology", {{"study", std::move(envelope)}},
                                            note, prep->docId, token);
    prep->reservationToken = 0; // a matching launch consumes the reservation either way
    if (!launched) {
      failStaticModalPrep(st, prep,
                          note.empty() ? std::string("Topology solver failed to start") : note);
      return;
    }
    prepInFlight_ = false;
    staticModalPrep_.reset();
    topoLiveIter_.clear();
    topoLiveObjective_.clear();
    topoLiveVolume_.clear();
    topoLiveChange_.clear();
    for (auto &study : studies_)
      if (study.id == prep->studyId) {
        study.topoStatus = "Optimizing\xe2\x80\xa6";
        study.topoStatusKind = 0;
      }
    st.addLog(note.empty() ? "[topology] run started" : "[topology] " + note);
    if (simOriginActive(st, this, prep->docId))
      st.toast(ui::ToastLevel::Info, "Topology optimization started");
    return;
  }
  if ((isStaticFamily(prep->type) || prep->type == StudyType::Buckling) &&
      prep->fixtures.empty()) {
    failStaticModalPrep(st, prep, "Add a fixture before running");
    return;
  }

  nlohmann::json fixtures = nlohmann::json::array();
  for (std::size_t i = 0; i < prep->fixtures.size(); ++i)
    forEachBoundaryFaceset(prep->fixtures[i], [&](const nlohmann::json &resolved) {
      auto face = resolved;
      if (i < prep->fixtureSelectors.size())
        applyFacesetSettings(face, prep->fixtureSelectors[i]);
      if (i < prep->fixtureDefinitions.size())
        applyFacesetSettings(face, prep->fixtureDefinitions[i]);
      fixtures.push_back(std::move(face));
    });
  // One faceset for all faces of a load or a mass. Null when none was found.
  const auto facesOf = [](const StaticModalPrep::Load &load) {
    nlohmann::json facesets = nlohmann::json::array();
    const auto &row = load.definition;
    for (std::size_t i = 0; i < load.resolved.size(); ++i)
      forEachBoundaryFaceset(load.resolved[i], [&](const nlohmann::json &resolved) {
        auto face = resolved;
        if (i < load.selectors.size())
          applyFacesetSettings(face, load.selectors[i]);
        if (row.contains("faces")) {
          const auto &authored = row["faces"];
          if (authored.is_array() && i < authored.size())
            applyFacesetSettings(face, authored[i]);
          else if (authored.is_object())
            applyFacesetSettings(face, authored);
        }
        facesets.push_back(std::move(face));
      });
    if (facesets.empty()) return nlohmann::json();
    return facesets.size() == 1 ? nlohmann::json(facesets[0]) : nlohmann::json{{"facesets", std::move(facesets)}};
  };
  nlohmann::json study = {{"step_path", prep->resolvedStepPath},
                          {"material", prep->type == StudyType::ThermalFea
                                           ? prep->thermalMaterial : prep->material},
                          {"fixtures", std::move(fixtures)}};
  if (prep->type == StudyType::ThermalFea) {
    for (auto &face : study["fixtures"])
      if (!face.contains("temp_c"))
        face["temp_c"] = prep->thermFixTempC;
    if (!prep->thermalTransient.is_null())
      study["transient"] = prep->thermalTransient;
  }
  if (!isFlowFamily(prep->type))
    addMeshParams(study, prep->meshOptions, prep->meshOptions.meshOrder,
                  prep->type == StudyType::ThermalFea ||
                      supportsLearnedAdvisor(prep->type));
  if (!isFlowFamily(prep->type)) {
    const auto &record = prep->canonical;
    // GUI aliases supply defaults; explicitly authored native fields are authoritative.
    if (record.contains("material") && record["material"].is_object()) {
      if (record["material"].contains("per_body") &&
          !takesBodyMaterials(prep->type)) {
        failStaticModalPrep(st, prep, "This study takes one material for the whole part.");
        return;
      }
      auto material = record["material"].contains("E1_mpa") ? nlohmann::json::object() : study["material"];
      material.update(record["material"]);
      study["material"] = std::move(material);
    }
    if (prep->type == StudyType::ThermalFea) {
      applyHeatRecord(study, record);
      copyNativeKeys(study, record, {"k_w_mk"});
      if (study.contains("transient") && study["transient"].is_object())
        study["transient"]["plot_frames"] = 48; // states to play over time
    }
    copyNativeKeys(study, record,
                   {"fineness", "mesh_order", "order", "target_size_mm", "min_size_mm",
                    "max_size_mm", "learned_advisor", "advisor_max_dof", "adapt",
                    "interfaces", "bond_gap_mm", "contact"});
    if (takesScatter(prep->type)) copyNativeKeys(study, record, {"scatter"});
    // Without bolts or welds, parts that touch swing together. One that is joined to nothing held is refused by name.
    if (vibrates(prep->type)) {
      const auto has = [&](const char *key) { return record.contains(key) && !record[key].empty(); };
      if (has("welds")) study["welds"] = record["welds"];
      if (has("bolts")) {
        copyNativeKeys(study, record, {"bolts", "bolt_friction"});
        if (!study.contains("contact")) study["contact"] = {{"max_gap_mm", 0.5}};
      } else if (!has("welds") && !study.contains("interfaces")) {
        study["interfaces"] = {{"default", "bonded"}};
      }
    }
    if (isStaticFamily(prep->type) || prep->type == StudyType::Fatigue) {
      if (!solvesFriction(record)) // it replaces the grip that bolted faces have otherwise
        copyNativeKeys(study, record, {"bolt_friction"});
      for (const char *key : {"bolts", "welds"})
        if (record.contains(key) && record[key].is_array() && !record[key].empty()) {
          study[key] = record[key];
          // Bolts and welds hold parts that press on each other.
          if (prep->type == StudyType::Fatigue && !study.contains("contact"))
            study["contact"] = {{"max_gap_mm", 0.5}};
        }
    }
    if (prep->type == StudyType::Contact) {
      study.erase("adapt");
      if (!study.contains("contact")) // a study saved before it ran on the real parts
        study["contact"] = {{"max_gap_mm", 0.5}};
    }
    if (takesWeight(prep->type)) {
      copyNativeKeys(study, record, {"gravity_g"});
      if (takesRotation(prep->type)) copyNativeKeys(study, record, {"rotation"});
    }
    for (const auto &load : prep->loads)
      if (load.mass) {
        nlohmann::json mass = {{"faces", facesOf(load)}};
        copyNativeKeys(mass, load.definition, {"mass_g", "at", "size_mm"});
        study["masses"].push_back(std::move(mass));
      }
    if (takesHeat(prep->type) && record.contains("temperature")) {
      const auto &given = record["temperature"];
      nlohmann::json &out = study["temperature"];
      copyNativeKeys(out, given, {"uniform_c", "reference_c"});
      if (!prep->heat.is_null()) {
        nlohmann::json heat = {{"material", prep->heat["material"]}, {"fixtures", nlohmann::json::array()},
                               {"loads", nlohmann::json::array()}};
        copyNativeKeys(heat, prep->heat, {"transient"});
        for (const auto &load : prep->loads) {
          if (load.heat == StaticModalPrep::Load::Heat::None) continue;
          nlohmann::json faces = facesOf(load);
          if (faces.is_null()) {
            failStaticModalPrep(st, prep, "A face of the heat study was not found on the part. Pick it again there.");
            return;
          }
          if (load.heat == StaticModalPrep::Load::Heat::Held) {
            forEachBoundaryFaceset(faces, [&](nlohmann::json face) {
              if (!face.contains("temp_c")) face["temp_c"] = load.definition["temp_c"];
              heat["fixtures"].push_back(std::move(face));
            });
          } else {
            nlohmann::json item = {{"faces", std::move(faces)}};
            heatLoad(item, load.definition);
            heat["loads"].push_back(std::move(item));
          }
        }
        out["heat"] = std::move(heat);
      }
      const double alpha = given.value("alpha_per_k", prep->heatAlpha);
      auto &material = study["material"];
      if (material.contains("per_body")) {
        for (auto &body : material["per_body"])
          if (body.is_object() && !body.contains("alpha_per_k") && given.contains("alpha_per_k")) body["alpha_per_k"] = alpha;
        if (material.contains("default") && material["default"].is_object() && !material["default"].contains("alpha_per_k"))
          material["default"]["alpha_per_k"] = alpha;
      } else if (!material.contains("alpha_per_k") || given.contains("alpha_per_k")) {
        material["alpha_per_k"] = alpha;
      }
    }
    if (prep->type == StudyType::FreqResponse) {
      const Shake shake = shakeOf(record);
      auto &motion = study["base_motion"];
      const bool several = shake.direction.is_array() && !shake.direction.empty() && shake.direction[0].is_array();
      motion = {{several ? "axes" : "direction", shake.direction},
                {"damping", record.value("zeta", nlohmann::json(shake.damping))},
                {"accel_g", record.value("base_accel_g", nlohmann::json(shake.accelG))},
                {"sweep_hz", record.value("sweep_hz", nlohmann::json{10.0, 2000.0})}};
      // One point has no width, so there is no random stress.
      if (const auto psd = record.find("psd_breakpoints");
          psd != record.end() && psd->is_array() && psd->size() > 1)
        motion["psd"] = *psd;
      copyNativeKeys(motion, record, {"shock_levels", "shock_q", "duration_s", "damping_levels", "sweep_oct_min", "sweeps", "life_used"});
      if (const auto places = record.find("response_at"); places != record.end() && places->is_array() && !places->empty())
        motion["response_at"] = *places;
      if (record.contains("sine_levels")) {
        motion["sine_levels"] = record["sine_levels"];
        if (!record.contains("sweep_hz")) motion.erase("sweep_hz"); // all of them
      }
    }
    // Canonical mesh aliases are used only when the native key was not explicitly authored.
    for (const auto &alias : {std::pair<const char *, const char *>{"mesh_fineness", "fineness"},
                              {"mesh_target_mm", "target_size_mm"},
                              {"mesh_min_mm", "min_size_mm"}})
      if (!record.contains(alias.second) && record.contains(alias.first) &&
          record[alias.first].is_number() && record[alias.first].get<double>() > 0.0)
        study[alias.second] = record[alias.first];
    if (!record.contains("mesh_order") && record.contains("order"))
      study["mesh_order"] = record["order"];
  }

  std::string note;
  bool launched = false;
  const std::uint64_t token = prep->reservationToken;
  const bool forces = std::any_of(prep->loads.begin(), prep->loads.end(), [](const auto &load) { return !load.mass; });
  if (vibrates(prep->type) ? forces : takesWeight(prep->type) || prep->type == StudyType::ThermalFea) {
    nlohmann::json loads = nlohmann::json::array(), swinging = nlohmann::json::array();
    for (const auto &load : prep->loads) {
      if (load.mass || load.heat != StaticModalPrep::Load::Heat::None) continue;
      const auto &row = load.definition;
      nlohmann::json points = facesOf(load);
      if (prep->type == StudyType::ThermalFea && points.is_null()) {
        failStaticModalPrep(st, prep,
                            "Every thermal load needs at least one resolved face");
        return;
      }
      if (points.is_null()) points = {{"facesets", nlohmann::json::array()}};
      nlohmann::json item = {{"faces", std::move(points)}};
      if (prep->type == StudyType::ThermalFea) {
        heatLoad(item, row);
      } else {
        const bool pressure = row.value("type", std::string()) == "pressure" ||
                              row.contains("pressure");
        item["type"] = pressure ? "pressure" : "force";
        if (pressure)
          item["magnitude"] = row.contains("magnitude")
                                  ? row["magnitude"] : row.value("pressure", nlohmann::json(0.1));
        else {
          item["vector"] = row.contains("vector") ? row["vector"]
                              : row.contains("force") ? row["force"]
                                                      : row.value("vec", nlohmann::json::array());
          copyNativeKeys(item, row, {"at", "moment"});
        }
      }
      const bool swings = prep->type == StudyType::FreqResponse && row.value("swings", nlohmann::json()) == true;
      (swings ? swinging : loads).push_back(std::move(item));
    }
    if (!swinging.empty()) {
      auto &motion = study["base_motion"];
      for (const char *key : {"direction", "axes", "accel_g"}) motion.erase(key);
      motion["force"] = std::move(swinging);
    }
    if (!vibrates(prep->type) || !loads.empty()) study["loads"] = std::move(loads);
  }
  if (isStaticFamily(prep->type) || prep->type == StudyType::Buckling ||
      prep->type == StudyType::Fatigue || prep->type == StudyType::ThermalFea) {
    if (prep->type == StudyType::Fatigue) {
      study["fatigue"] = prep->fatigue;
      if (prep->canonical.contains("fatigue")) {
        const auto &fatigue = prep->canonical["fatigue"];
        copyNativeKeys(study["fatigue"], fatigue,
                       {"load_ratio", "se_corrected_mpa", "se_base_mpa",
                        "ultimate_mpa", "yield_mpa"});
        if (fatigue.contains("load_type") && fatigue["load_type"].is_string()) {
          study["fatigue"]["load_type"] = fatigue["load_type"];
          if (!fatigue.contains("lmin") && !fatigue.contains("lmax")) {
            study["fatigue"].erase("lmin");
            study["fatigue"].erase("lmax");
          }
        }
      }
    }
    const char *method = prep->type == StudyType::Buckling
                             ? "sim_run_buckling"
                             : prep->type == StudyType::Fatigue
                                   ? "sim_run_fatigue"
                                   : prep->type == StudyType::ThermalFea
                                         ? "sim_run_thermal"
                                         : (study.contains("adapt") && !study["adapt"].is_null()
                                                ? "sim_run_adaptive" : "sim_run_static");
    nlohmann::json params{{"study", std::move(study)}};
    if (prep->type == StudyType::Buckling) {
      params["n_modes"] = prep->canonical.value("n_modes", nlohmann::json(prep->nModes));
      copyNativeKeys(params, prep->canonical, {"max_load_factor"});
    }
    launched = prep->sim->launch(method, std::move(params), note, prep->docId, token);
  } else if (isFlowFamily(prep->type)) {
    prep->flowParams["stl_path"] = prep->resolvedStepPath;
    launched = prep->sim->launch("sim_run_flow", std::move(prep->flowParams),
                                note, prep->docId, token);
  } else {
    if (prep->type == StudyType::FreqResponse)
      prep->resolvedMaterial = study["material"];
    if (prep->type == StudyType::FreqResponse && prep->canonical.value("every_mode", false))
      study["up_to_hz"] = "input";
    else if (const double hz = prep->canonical.value("up_to_hz", 0.0); prep->type == StudyType::Modal && hz > 0.0)
      study["up_to_hz"] = hz;
    if (const double share = prep->canonical.value("mass_percent", 0.0); prep->type == StudyType::Modal && share > 0.0)
      study["mass_percent"] = share;
    nlohmann::json modes = prep->canonical.value("n_modes", nlohmann::json(prep->nModes));
    // Of a part that floats the first six are motions of the whole, which nobody asks for.
    if (modes.is_number_integer() && study.value("fixtures", nlohmann::json()).empty())
      modes = modes.get<int>() + 6;
    launched = prep->sim->launch("sim_run_modal", {{"study", std::move(study)}, {"n_modes", std::move(modes)}}, note, prep->docId, token);
  }
  // A matching launch consumes the reservation on both success and failure.
  prep->reservationToken = 0;
  if (!launched) {
    failStaticModalPrep(
        st, prep,
        note.empty() ? std::string("Simulation failed to start") : note);
    return;
  }

  prepInFlight_ = false;
  if (isFlowFamily(prep->type))
    staticModalPrep_.reset();
  st.addLog(note.empty() ? "[sim] simulation started" : note);
  if (simOriginActive(st, this, prep->docId))
    st.toast(ui::ToastLevel::Info,
             note.empty() ? "Simulation started" : note);
}

void SimManager::tick(AppState &st) {
  appSt_ = &st;
  syncStudies(st); // material keys + setup normalisation, kept off the draw path
  if (sel_ >= 0 && sel_ < (int)studies_.size() && isFlowFamily(studies_[sel_].type))
    syncFlowStudy(st, studies_[sel_]);
  startOpenfoamWhenSaved(st);
  syncPickIdentities(st);
  syncResultView(st); // keep the viewport in step with the result/model view
                      // (every frame, cheap)
  tickMotion(st);     // advance motion playback frame if playing
  animation_.sync(st, resultShown_ && sel_ >= 0 && sel_ < (int)studies_.size() ? &studies_[sel_] : nullptr);
  // Footer run clock: one start time per run of this manager (prep, solver job, worker call or
  // motion sample), whichever path launched it.
  {
    const bool active = running_ || advRunning_ || motionRun_ != nullptr;
    if (active && !runWasActive_) {
      runStartTime_ = ImGui::GetTime();
      runPct_ = -1;
      runStageText_.clear();
    }
    if (!active)
      runStartTime_ = -1.0;
    runWasActive_ = active;
  }
  // WASM: finish legend/deform once loadDocMeshAsync has committed the overlay
  // mesh.
  if (!pendingOverlayStudyId_.empty() &&
      (st.docMeshHasScalar || st.docMeshHasDisp)) {
    for (auto &ss : studies_) {
      if (ss.id != pendingOverlayStudyId_)
        continue;
      finishResultOverlay(st, ss);
      pendingOverlayStudyId_.clear();
      break;
    }
  }
  // EM gating: probe the em_* backend ONCE when the Simulate workspace is
  // active (async — the callback lands in a later st.rpc.drain(); no per-frame
  // or synchronous worker traffic).
  if (emStatus_ == 0 && !emProbeInflight_ &&
      st.activeWorkspace == AppState::Workspace::Simulate)
    probeEmStatus(st);
  // Probe the multiphysics capability doctor (ccx / handoff seams) +
  // fw_status the same way — once, async, only while the Simulate workspace is
  // up. What was missing is looked for again after each program that setup installs.
  if (toolSetupSteps_ != st.toolSetupSteps && !capsInflight_ && !fwProbeInflight_) {
    toolSetupSteps_ = st.toolSetupSteps;
    const auto ccx = caps_.find("ccx");
    if (capsStatus_ == 1 && (ccx == caps_.end() || !ccx->is_object() || !ccx->value("found", false) ||
                             !openfoamBlocker().empty()))
      capsStatus_ = 0;
    if (fwStatus_ == 1 && !fwCanEmulate_)
      fwStatus_ = 0;
  }
  if (capsStatus_ < 0 && ImGui::GetTime() >= capsRetryT_)
    capsStatus_ = 0;
  if (capsStatus_ == 0 && !capsInflight_ &&
      st.activeWorkspace == AppState::Workspace::Simulate)
    probeCaps(st);
  if (fwStatus_ == 0 && !fwProbeInflight_ &&
      st.activeWorkspace == AppState::Workspace::Simulate)
    probeFwStatus(st);
  drainSimClientJob(st);

  // ---- topology: capability probe, deferred panel actions (file reads / overlay loads /
  // exports stay off the draw path), artifact checks and the live convergence copy.
  const bool simWs = st.activeWorkspace == AppState::Workspace::Simulate;
  bool anyTopology = false;
  for (const auto &study : studies_)
    anyTopology = anyTopology || study.type == StudyType::Topology;
  if (!topoCapsRequested_ && (simWs || anyTopology))
    probeTopologyCaps(st);
  processTopologyActions(st);
  if (sel_ >= 0 && sel_ < (int)studies_.size() &&
      studies_[sel_].type == StudyType::Topology) {
    Study &ts = studies_[sel_];
    syncTopologyViews(ts);
    refreshTopologyRunsView(st, ts);
    if (topoSetupKeyStudy_ != ts.id ||
        topoSetupKeyGeneration_ != parameterSourceGeneration_) {
      topoSetupKeyNow_ = topology::setupKey(studyToJson(ts));
      topoSetupKeyStudy_ = ts.id;
      topoSetupKeyGeneration_ = parameterSourceGeneration_;
    }
    // Entering Results shows the selected (else latest) run's overlay once, silently when
    // that run has no usable overlay (the panel says why).
    const nlohmann::json &runs = ts.topoRunsView;
    if (simWs && node_ == SimNode::Results && ts.overlayPath.empty() && runs.is_array() &&
        !runs.empty()) {
      const std::string runId = topoResultsView_.selectedRunId.empty()
                                    ? topoRunIdOf(runs.back(), runs.size() - 1)
                                    : topoResultsView_.selectedRunId;
      const std::string key = ts.id + "|" + runId;
      if (topoAutoShowKey_ != key) {
        topoAutoShowKey_ = key;
        const nlohmann::json *run = topoFindRun(runs, runId);
        if (run && topoOverlayArtifact(*run).is_object())
          showTopologyRun(st, ts, runId);
      }
    }
  }
  if (st.simClient && running_ && !topoRunMeta_.runId.empty()) {
    const std::uint64_t rev = st.simClient->iterationRevision();
    if (rev != topoIterRevision_) {
      topoIterRevision_ = rev;
      topoLiveIter_.clear();
      topoLiveObjective_.clear();
      topoLiveVolume_.clear();
      topoLiveChange_.clear();
      topoLiveMaxIter_ = 0;
      for (const auto &it : st.simClient->iterationHistory()) {
        topoLiveMaxIter_ = it.maxIterations;
        topoLiveIter_.push_back(it.index);
        // Filter once per history revision, not into a temporary chart buffer every frame.
        if (std::isfinite(it.objective))
          topoLiveObjective_.push_back(it.objective);
        if (std::isfinite(it.volumeFraction))
          topoLiveVolume_.push_back(it.volumeFraction);
        if (std::isfinite(it.designChange))
          topoLiveChange_.push_back(it.designChange);
      }
    }
  }
  syncPaneContext(st); // ribbon study context + study-scoped status line
}

// Show the plot a structural or thermal solver returned, starting with `field`. The numbers stay
// useful without one; the panel then says that there is no plot.
void SimManager::showSolvedField(AppState &st, Study &s, const nlohmann::json &res,
                                 const char *field, bool uiActive) {
  s.overlayPath = res.contains("overlay_aicm") && res["overlay_aicm"].is_string()
                      ? res["overlay_aicm"].get<std::string>()
                      : std::string();
  resultShown_ = false;
  shownStudyId_.clear();
  if (s.overlayPath.empty()) {
    s.solverNotes.push_back("This solver route returned validated numeric results but no "
                            "viewport field overlay.");
  } else if (uiActive) {
    st.activeScalarField = field;
    applyResultField(st, s);
    resultShown_ = true;
    shownStudyId_ = s.id;
  }
}

void SimManager::drainSimClientJob(AppState &st) {
  if (!st.simClient)
    return;
  auto *sim = st.simClient;
  auto &job = sim->job();

  // The frame loop ticks only the active manager. Route a shared-client job to
  // the manager owned by its stable document id so tab switches cannot strand
  // progress or a ready completion.
  const bool owns =
      (job.ownerDocId.empty() && running_) ||
      (!job.ownerDocId.empty() && job.ownerDocId == lastDocId_);
  if (!owns) {
    if (!job.ownerDocId.empty()) {
      for (auto &tab : st.docTabs) {
        if (tab.docId != job.ownerDocId || !tab.session ||
            !tab.session->sim || tab.session->sim.get() == this)
          continue;
        tab.session->sim->drainSimClientJob(st);
        return;
      }
    }
    // Keep a completed result parked while its owning tab still exists, but do
    // not let a closed document's orphaned completion block every future run.
    if (job.ready.load()) {
      bool ownerStillOpen = false;
      for (const auto &tab : st.docTabs)
        ownerStillOpen = ownerStillOpen || tab.docId == job.ownerDocId;
      if (!ownerStillOpen) {
        job.ready = false;
        running_ = false;
        runningStudy_ = -1;
        runningStudyId_.clear();
        st.addLog("[sim] discarded completion for a closed document");
      }
    }
    return;
  }
  const bool uiActive =
      job.ownerDocId.empty()
          ? st.simManager == this
          : simOriginActive(st, this, job.ownerDocId);
  // The solver job owns the phase now (job chip + footer); drop the prep notice.
  if (uiActive && !prepInFlight_ && job.running.load() && st.status == kSimPreparingStatus)
    st.status.clear();

  {
    std::vector<core::SimProgress> evs;
    {
      std::lock_guard<std::mutex> lk(job.evMtx);
      if (!job.events.empty())
        evs.swap(job.events);
    }
    for (auto &ev : evs) {
      // Footer progress (runUi): the latest percentage and a readable stage line. A native event
      // carries its own fraction (iteration or meshing cells) or none — never the previous
      // stage's percentage.
      if (ev.pct > 0) {
        runPct_ = ev.pct;
      } else if (ev.elapsedS >= 0.0) {
        const float frac = simStageFraction(ev.stage, ev.text);
        runPct_ = frac >= 0.0f ? (int)(frac * 100.0f) : -1;
      }
      {
        std::string stage = stageDisplay(ev);
        if (!stage.empty())
          runStageText_ = std::move(stage);
      }
      // The pane footer and the status bar's job chip show the stage; the left status line is
      // not a third copy: the start notice clears once progress flows.
      if (uiActive && st.status == kSimPreparingStatus)
        st.status.clear();
      if (uiActive)
        st.statusKind = sim->cancelRequested() ? 1 : 0;
      if (ev.hasTrace) {
        int traceStudy = -1;
        if (!runningStudyId_.empty()) {
          for (int i = 0; i < (int)studies_.size(); ++i)
            if (studies_[i].id == runningStudyId_) {
              traceStudy = i;
              break;
            }
        }
        if (traceStudy < 0 && runningStudy_ >= 0 &&
            runningStudy_ < (int)studies_.size())
          traceStudy = runningStudy_;
        if (traceStudy >= 0)
          appendDragSample(studies_[traceStudy], (float)ev.traceDrag);
      }
    }
  }

  if (job.ready.exchange(false)) {
    std::lock_guard<std::mutex> lk(job.mtx);
    if (job.method == "sim_run_pipe_flow" && piping_.flowJobActive()) {
      // The Piping panel's internal-flow run: no FEA study is involved.
      piping_.finishFlowJob(st, job.ok, job.cancelled, job.result, job.error,
                            job.ownerDocId.empty() ? lastDocId_ : job.ownerDocId);
      if (uiActive) {
        st.status = job.ok ? "Internal flow complete"
                           : (job.cancelled ? "Internal flow cancelled" : "Internal flow failed");
        st.statusKind = job.ok ? 0 : (job.cancelled ? 1 : 2);
      }
      return;
    }
    running_ = false;
    const std::string ownerDocId =
        job.ownerDocId.empty() ? lastDocId_ : job.ownerDocId;
    int si = -1;
    if (!runningStudyId_.empty()) {
      for (int i = 0; i < (int)studies_.size(); ++i)
        if (studies_[i].id == runningStudyId_) {
          si = i;
          break;
        }
    }
    if (si < 0)
      si = runningStudy_;
    runningStudyId_.clear();
    runningStudy_ = -1;
    if (si < 0 || si >= (int)studies_.size())
      return;
    Study &s = studies_[si];
    const auto completedPrep = staticModalPrep_;
    if (completedPrep && completedPrep->docId == ownerDocId &&
        completedPrep->studyId == s.id) {
      if (s.type != StudyType::FreqResponse || !job.ok)
        staticModalPrep_.reset();
      if (!nativeSourceCurrent(st, ownerDocId, completedPrep->sourceGeometryKey,
                               completedPrep->sourceMutationGen) ||
          savedresult::setup(studyToJson(s)) != savedresult::setup(completedPrep->canonical)) {
        staticModalPrep_.reset();
        clearTransientResult(s);
        s.summary = "Run discarded: the part or study setup changed. Run again.";
        persist(st, ownerDocId, s);
        st.addLog("[sim] " + s.summary);
        return;
      }
    }
    if (s.type == StudyType::Topology) {
      // Completed, refused, infeasible, iteration-limited and cancelled native results are all
      // retained as runs (job.result carries the partial/diagnostic object on !ok).
      finishTopologyRun(st, s, ownerDocId, uiActive);
      return;
    }
    if (!job.ok) {
      if (job.cancelled) {
        s.summary = "Run cancelled";
        if (uiActive) {
          st.status = s.summary;
          st.statusKind = 1;
        }
      } else {
        s.summary = "Run failed: " + job.error;
        if (job.errorCode == "outside_proven_range") {
          openfoamOfferFor_ = s.id;
          if (openfoamOffered()) // the offer is on the Run page
            runPage_ = RunPageView{s.id, node_, false};
        }
        if (uiActive) {
          st.status = s.summary;
          st.statusKind = 2;
        }
      }
      st.addLog("[sim] " + s.summary);
      persist(st, ownerDocId, s);
      return;
    }
    const auto &res = job.result;
    s.hasResult = false;
    auto rejectResult = [&](const std::string &why) {
      s.summary = "Run failed: " + why;
      if (uiActive) {
        st.status = s.summary;
        st.statusKind = 2;
      }
      st.addLog("[sim] " + s.summary);
      persist(st, ownerDocId, s);
    };
    clearMeshPreview(); // a fresh result supersedes any setup-time mesh preview
    // Echo whatever the solver reported it did (pressure area, fall-backs, …)
    // for transparency.
    s.solverNotes.clear();
    if (res.contains("solver_notes") && res["solver_notes"].is_array())
      for (const auto &n : res["solver_notes"])
        if (n.is_string())
          s.solverNotes.push_back(n.get<std::string>());
    s.warnings = savedresult::warnings(res);
    // Optional shared core-advisor envelope. Absent for every solver route that
    // does not carry one, which leaves s.advisor default-constructed and the
    // whole advisor UI silent — the pre-advisor behaviour, unchanged.
    s.advisor = parseAdvisor(res);
    if (isFlowFamily(s.type)) {
      const bool isThermal =
          res.contains("scalar_fields") && res["scalar_fields"].is_array() &&
          std::find(res["scalar_fields"].begin(), res["scalar_fields"].end(),
                    "temperature") != res["scalar_fields"].end();
      double drag = 0.0, lift = 0.0, side = 0.0, cd = 0.0, cl = 0.0,
             re = 0.0, area = 0.0, cpMin = 0.0, cpMax = 0.0, vmax = 0.0;
      const bool validCommon =
          finiteNumber(res, "reynolds", re) && re > 0.0 &&
          finiteNumber(res, "frontal_area_mm2", area) && area > 0.0 &&
          finiteNumber(res, "cp_min", cpMin) &&
          finiteNumber(res, "cp_max", cpMax) && cpMax >= cpMin &&
          finiteNumber(res, "vmax_mps", vmax) && vmax >= 0.0;
      const bool validForces =
          isThermal || (finiteNumber(res, "drag_n", drag) &&
                        finiteNumber(res, "lift_n", lift) &&
                        finiteNumber(res, "side_n", side) &&
                        finiteNumber(res, "cd", cd) &&
                        finiteNumber(res, "cl", cl));
      const bool diverged =
          res.contains("diverged") && res["diverged"].is_boolean() &&
          res["diverged"].get<bool>();
      const bool converged =
          res.contains("converged") && res["converged"].is_boolean() &&
          res["converged"].get<bool>();
      if (!validCommon || !validForces || diverged || !converged) {
        rejectResult(diverged
                         ? "flow solver reported divergence"
                         : (!converged
                                ? (res.contains("settled") && res["settled"] == false
                                       ? "OpenFOAM found no settled answer, so no drag is shown. "
                                         "This is common for long blunt shapes across the flow."
                                       : "flow solver did not converge")
                                : "flow solver returned incomplete/non-finite fields"));
        return;
      }
      s.dragN = drag;
      s.liftN = lift;
      s.sideN = side;
      s.cd = cd;
      s.cl = cl;
      s.ld = (std::fabs(cd) > 1e-12) ? cl / cd : 0.0;
      if (isThermal || !finiteNumber(res, "lift_error_n", s.liftError))
        s.liftError = -1.0;
      if (isThermal || !finiteNumber(res, "side_error_n", s.sideError))
        s.sideError = -1.0;
      // The drag's own error, like the lift's: without what comparisons with references showed.
      double ownDrag = -1.0, sampling = 0.0, gridChange = 0.0, mesh = 0.0;
      if (finiteNumber(res, "sampling_error_pct", sampling) &&
          finiteNumber(res, "grid_change_pct", gridChange))
        ownDrag = 0.01 * (sampling + gridChange) * std::fabs(drag);
      else if (finiteNumber(res, "cd_mesh_error", mesh) && mesh >= 0.0 && std::fabs(cd) > 1e-12)
        ownDrag = mesh * std::fabs(drag / cd);
      s.ldError = savedresult::ratioError(lift, s.liftError, drag, ownDrag);
      // The fast solver states a percentage, OpenFOAM a coefficient (-1 = never compared).
      double error = 0.0, meshError = 0.0;
      s.dragError.clear();
      if (finiteNumber(res, "drag_error_pct", error))
        s.dragError = "\xc2\xb1" + kit::fmtValue(error, 2) + "%";
      else if (!isThermal && finiteNumber(res, "cd_error", error)) {
        s.dragError = error < 0.0 || std::fabs(cd) < 1e-12
                          ? std::string("Unchecked")
                          : "\xc2\xb1" + kit::fmtValue(100.0 * error / std::fabs(cd), 2) + "%";
        if (error >= 0.0 && finiteNumber(res, "cd_mesh_error", meshError) && meshError < 0.0)
          s.dragError += " + mesh error";
      }
      s.reynolds = re;
      s.frontalMm2 = area;
      s.refAreaMm2 = area;
      double refArea = 0.0;
      if (finiteNumber(res, "ref_area_mm2", refArea) && refArea > 0.0)
        s.refAreaMm2 = refArea;
      s.cpMin = cpMin;
      s.cpMax = cpMax;
      s.vmaxMps = vmax;
      s.flowFields.clear();
      if (res.contains("scalar_fields") && res["scalar_fields"].is_array())
        for (const auto &f : res["scalar_fields"])
          if (f.is_string())
            s.flowFields.push_back(f.get<std::string>());
      // Thermal studies don't report drag; show the temperature/heat headline
      // from the banner.
      if (isThermal)
        s.summary = "Surface " + kit::fmtQuantity(s.cpMin, "\xc2\xb0" "C", 3) + " to " +
                    kit::fmtQuantity(s.cpMax, "\xc2\xb0" "C", 3) + " \xc2\xb7 inlet " +
                    kit::fmtQuantity(s.flowInletTempC, "\xc2\xb0" "C", 3);
      else
        s.summary = "Drag " + kit::fmtQuantity(s.dragN, "N", 3) + " \xc2\xb7 lift " +
                    withError(s.liftN, s.liftError, "N") + " \xc2\xb7 Cd " +
                    kit::fmtValue(s.cd, 3) +
                    (s.dragError.empty() ? std::string()
                                         : " \xc2\xb7 drag error " +
                                               (s.dragError == "Unchecked" ? "unchecked" : s.dragError));
      s.banner = res.contains("reynolds_note") &&
                         res["reynolds_note"].is_string()
                     ? res["reynolds_note"].get<std::string>()
                     : std::string();
      s.overlayPath.clear();
      if (res.contains("overlay_aicm") && res["overlay_aicm"].is_string())
        s.overlayPath = res["overlay_aicm"].get<std::string>();
      else if (res.contains("lines_aicm") && res["lines_aicm"].is_string())
        s.overlayPath = res["lines_aicm"].get<std::string>();
      if (s.overlayPath.empty()) {
        s.solverNotes.push_back(
            "The solver did not return a display field. Numerical forces and "
            "coefficients are retained; pressure coloring, streamlines and "
            "velocity slices are unavailable for this run.");
        if (uiActive)
          restoreModelMesh(st);
        resultShown_ = false;
        shownStudyId_.clear();
      } else if (uiActive) {
        st.activeScalarField = isThermal ? "temperature" : "pressure_cp";
        flowShowStreamlines_ = true;
        flowShowSlices_ = false;
        applyResultField(st, s);
        resultShown_ = true;
        shownStudyId_ = s.id;
        rebuildFlowLines(st, s);
      } else {
        resultShown_ = false;
        shownStudyId_.clear();
      }
      s.hasResult = true;
      st.addLog("[sim] flow done: " + s.summary);
    } else if (s.type == StudyType::Buckling) {
      double factor = 0.0, critical = 0.0;
      if (!finiteNumber(res, "critical_load_factor", factor) || factor <= 0.0 ||
          !res.contains("modes") || !res["modes"].is_array() || res["modes"].empty()) {
        rejectResult("buckling solver returned no finite positive mode");
        return;
      }
      s.nNodes = res.value("n_nodes", 0);
      s.nElems = res.value("n_elems", 0);
      s.nDof = res.value("n_dof", 0);
      s.advResult = nlohmann::json::object();
      for (const char *key : {"modes", "critical_load_factor", "critical_load_n",
                              "reference_load_n", "mesh_quality", "provenance",
                              "fos_note", "vtu_path", "yield_load_factor", "reference_pressure_mpa",
                              "critical_pressure_mpa", "pressure_direction", "mesh_error_percent",
                              "temperature_load", "critical_temperature", "ranges"})
        if (res.contains(key))
          s.advResult[key] = res[key];
      s.summary = "Lowest load factor " + kit::fmtValue(factor, 3);
      // Loads that balance each other, like the pressure round a tube, have no critical force.
      if (finiteNumber(res, "critical_pressure_mpa", critical))
        s.summary += " \xc2\xb7 critical pressure " + kit::fmtQuantity(critical, "MPa");
      else if (finiteNumber(res, "critical_load_n", critical))
        s.summary += " \xc2\xb7 critical load " + kit::fmtQuantityScaled(critical, "N", 4);
      else if (const std::string hot = bucklingHeat(s.advResult); !hot.empty())
        s.summary += " \xc2\xb7 buckles at " + hot;
      if (double yieldsAt = 0.0; finiteNumber(res, "yield_load_factor", yieldsAt) && yieldsAt < factor)
        s.summary += " \xc2\xb7 yields first, at factor " + kit::fmtValue(yieldsAt, 3);
      s.hasResult = true;
      st.addLog("[sim] buckling done: " + s.summary);
      showSolvedField(st, s, res, "buckling_mode", uiActive);
    } else if (s.type == StudyType::ThermalFea) {
      // Conduction solve (steady or transient): summary, flux audit and temperature plot.
      s.nNodes = res.value("n_nodes", 0);
      s.nElems = res.value("n_elems", 0);
      s.nDof = res.value("n_dof", 0);
      s.resultSummary = (res.contains("summary") && res["summary"].is_object())
                            ? res["summary"]
                            : nlohmann::json::object();
      double maxTemp = 0.0, minTemp = 0.0;
      const bool transient =
          res.contains("transient") && res["transient"].is_boolean() &&
          res["transient"].get<bool>();
      double maxTime = 0.0, finalMax = 0.0;
      if (s.nNodes <= 0 || s.nElems <= 0 ||
          !finiteNumber(s.resultSummary, "max_temp_c", maxTemp) ||
          !finiteNumber(s.resultSummary, "min_temp_c", minTemp) ||
          (transient &&
           (!finiteNumber(s.resultSummary, "max_temp_time_s", maxTime) ||
            !finiteNumber(s.resultSummary, "final_max_temp_c", finalMax)))) {
        rejectResult(
            "thermal solver returned no finite temperature solution");
        return;
      }
      nlohmann::json adv = nlohmann::json::object();
      adv["summary"] = s.resultSummary;
      if (res.contains("flux_summary"))
        adv["flux_summary"] = res["flux_summary"];
      if (res.contains("n_steps"))
        adv["n_steps"] = res["n_steps"];
      if (res.contains("transient"))
        adv["transient"] = res["transient"];
      if (res.contains("simhandoff"))
        adv["simhandoff"] = res["simhandoff"];
      copyNativeKeys(adv, res, {"frames", "plot_frames", "envelope_max", "provenance", "mesh_quality",
                                 "input_hash", "cache_hit", "solver_notes"});
      // Reduce nodal temperatures once when the result arrives. The graph and report use
      // the same peak for each saved time, without rescanning the full field during draw.
      if (adv.contains("frames") && adv["frames"].is_array()) {
        for (auto &frame : adv["frames"]) {
          if (!frame.contains("temperature") || !frame["temperature"].is_array()) continue;
          double peak = -std::numeric_limits<double>::infinity();
          for (const auto &t : frame["temperature"])
            if (t.is_number() && std::isfinite(t.get<double>()))
              peak = std::max(peak, t.get<double>());
          if (std::isfinite(peak)) frame["max_temp_c"] = peak;
        }
      }
      s.advResult = std::move(adv);
      const char *degC = "\xc2\xb0" "C";
      if (transient)
        s.summary = "Peak " + kit::fmtQuantity(maxTemp, degC, 4) + " at " +
                    kit::fmtQuantity(maxTime, "s", 3) + " \xc2\xb7 final max " +
                    kit::fmtQuantity(finalMax, degC, 4) + " \xc2\xb7 min " +
                    kit::fmtQuantity(minTemp, degC, 4);
      else
        s.summary = "Max " + kit::fmtQuantity(maxTemp, degC, 4) + " \xc2\xb7 min " +
                    kit::fmtQuantity(minTemp, degC, 4);
      s.hasResult = true;
      st.addLog("[sim] thermal FEA done: " + s.summary);
      showSolvedField(st, s, res, "temperature", uiActive);
    } else if (s.type == StudyType::FreqResponse) {
      // Stage 1 (modal eigen solve) landed — hand the mode shapes to the
      // worker's vibration post-processor (modal superposition; async, panel
      // stays live).
      s.nNodes = res.value("n_nodes", 0);
      s.nDof = res.value("n_dof", 0);
      s.freqs.clear();
      if (res.contains("freqs_hz") && res["freqs_hz"].is_array())
        for (const auto &v : res["freqs_hz"])
          if (v.is_number() && std::isfinite(v.get<double>()))
            s.freqs.push_back((float)v.get<double>());
      postFreqResponse(st, s, res, ownerDocId);
      return;
    } else {
      if (s.type == StudyType::Static && res.contains("adapt") &&
          res["adapt"].is_object()) {
        const auto &adapt = res["adapt"];
        s.adaptGlobalEta = adapt.value("global_eta", 0.0);
        s.adaptEtaTargetMet = adapt.value("eta_target_met", false);
        s.adaptStopReason = adapt.value("stop_reason", std::string());
        s.adaptPasses.clear();
        if (adapt.contains("passes") && adapt["passes"].is_array()) {
          for (const auto &p : adapt["passes"]) {
            if (!p.is_object())
              continue;
            Study::AdaptPass row;
            row.pass = p.value("pass", 0);
            row.nNodes = p.value("n_nodes", 0);
            row.nElems = p.value("n_elems", 0);
            row.nDof = p.value("n_dof", 0);
            row.elementSizeMm = p.value("element_size_mm", 0.0);
            row.globalEta = p.value("global_eta", 0.0);
            row.maxVonMisesMpa = p.value("max_von_mises_mpa", 0.0);
            row.maxDispMm = p.value("max_disp_mm", 0.0);
            row.note = simJsonText(p, "note", "note", "");
            s.adaptPasses.push_back(row);
          }
        }
      }
      // Mesh / system size for the Results metric table + solver transparency.
      s.nNodes = res.value("n_nodes", 0);
      s.nElems = res.value("n_elems", 0);
      s.nDof = res.value("n_dof", 0);
      s.resultSummary = (res.contains("summary") && res["summary"].is_object())
                            ? res["summary"]
                            : nlohmann::json::object();
      // Retain the bounded scalar evidence for printable reports without keeping nodal arrays.
      s.advResult = nlohmann::json::object();
      s.advResult["proportional_to_load"] = chudware::sim::proportional_to_load(res);
      copyNativeKeys(s.advResult, res, {"provenance", "input_hash", "mesh_quality", "mesh_type_used",
                                       "hot_spots", "median_von_mises_mpa", "hot_spot_cluster_radius_mm",
                                       "bolts", "welds", "directional", "contact", "plasticity", "body_load", "steady_load", "temperature_load",
                                       "effective_mass", "all_modes_counted", "n_rigid_modes", "joint", "reactions",
                                       "mesh_error_percent", "ranges"});
      if (s.nNodes <= 0 || s.nDof <= 0 ||
          (s.type != StudyType::Modal && s.nElems <= 0) ||
          (s.type == StudyType::Modal &&
           (!res.contains("freqs_hz") || !res["freqs_hz"].is_array() ||
            res["freqs_hz"].empty())) ||
          (s.type != StudyType::Modal && s.resultSummary.empty())) {
        rejectResult("structural solver returned an incomplete result");
        return;
      }
      if (s.type == StudyType::Modal) {
        for (const auto &v : res["freqs_hz"]) {
          if (!v.is_number() || !std::isfinite(v.get<double>()) ||
              v.get<double>() < 0.0) {
            rejectResult(
                "modal solver returned a non-finite/negative frequency");
            return;
          }
        }
      } else if (s.type == StudyType::Fatigue) {
        double se = 0.0, sut = 0.0;
        const int method =
            (s.fatigueMethod < 0 || s.fatigueMethod > 4)
                ? 0
                : s.fatigueMethod;
        if (!finiteNumber(s.resultSummary, "se_corrected_mpa", se) ||
            se <= 0.0 || !finiteNumber(s.resultSummary, "sut_mpa", sut) ||
            sut <= 0.0 || !s.resultSummary.contains("theories") ||
            !s.resultSummary["theories"].is_object() ||
            !s.resultSummary["theories"].contains(kTheoryKeys[method]) ||
            !s.resultSummary["theories"][kTheoryKeys[method]].is_object()) {
          rejectResult("fatigue solver returned no finite fatigue audit");
          return;
        }
        double sa = 0.0;
        if (!finiteNumber(
                s.resultSummary["theories"][kTheoryKeys[method]],
                "sa_eq_mpa", sa) ||
            sa <= 0.0) {
          rejectResult(
              "fatigue solver returned a zero or non-finite equivalent stress");
          return;
        }
      } else {
        double vm = 0.0, disp = 0.0, fos = 0.0;
        if (!finiteNumber(s.resultSummary, "max_von_mises_mpa", vm) ||
            vm <= 0.0 ||
            !finiteNumber(s.resultSummary, "max_disp_mm", disp) ||
            disp <= 0.0 ||
            (draftNote(s).empty() && loosenote::noSafetyFactor(s.resultSummary).empty() &&
             (!finiteNumber(s.resultSummary, "min_fos", fos) || fos <= 0.0))) {
          rejectResult(
              "static solver returned zero or non-finite response fields");
          return;
        }
      }
      s.freqs.clear();
      if (s.type == StudyType::Modal && res.contains("freqs_hz") &&
          res["freqs_hz"].is_array()) {
        std::string f;
        for (auto &v : res["freqs_hz"]) {
          s.freqs.push_back((float)v.get<double>());
          if (s.freqs.size() <= 4)
            f += (f.empty() ? "" : ", ") + kit::fmtValue(v.get<double>(), 4);
        }
        if (s.freqs.size() > 4)
          f += ", \xe2\x80\xa6";
        s.summary = s.freqs.empty() ? std::string("No modes found")
                                    : std::to_string(s.freqs.size()) +
                                          (s.freqs.size() == 1 ? " mode at " : " modes at ") + f +
                                          " Hz";
      } else if (s.type == StudyType::Fatigue && !s.resultSummary.empty()) {
        const auto &sm = s.resultSummary;
        const double SeC = sm.value("se_corrected_mpa", 0.0),
                     Sut = sm.value("sut_mpa", 0.0);
        const double SeD = reliability_ke(s.fatigueReliability) * SeC;
        const int m =
            (s.fatigueMethod < 0 || s.fatigueMethod > 4) ? 0 : s.fatigueMethod;
        double saeq = 0.0;
        if (sm.contains("theories") && sm["theories"].contains(kTheoryKeys[m]))
          saeq = sm["theories"][kTheoryKeys[m]].value("sa_eq_mpa", 0.0);
        const double fos = (saeq > 1e-9) ? SeD / saeq : 15.0;
        const double life = sn_life(saeq, SeD, Sut);
        s.summary = std::string(kTheoryNames[m]) + " \xc2\xb7 FoS " +
                    (saeq > 1e-9 ? kit::fmtValue(fos, 3) : std::string("15 or more")) +
                    " \xc2\xb7 " +
                    (life >= 1e6 ? std::string("infinite life (over 1,000,000 cycles)")
                                 : "life " + kit::fmtValue(life, 3) + " cycles");
        if (const auto yieldFos = loosenote::yieldFos(sm); yieldFos && *yieldFos < 1.0)
          s.summary = std::string(kTheoryNames[m]) + " \xc2\xb7 yields in the first cycle, yield FoS " +
                      kit::fmtValue(*yieldFos, 3);
        if (const std::string noLife = loosenote::noSafetyFactor(sm); !noLife.empty()) {
          s.summary = std::string(kTheoryNames[m]) + " \xc2\xb7 " + noLife;
        } else if (loosenote::affected(sm, "crit_sigma_a")) {
          const auto rest = loosenote::fatigueElsewhere(sm, kTheoryKeys[m]);
          s.summary += std::string(" (") + loosenote::words(sm, "crit_sigma_a").where +
                       (rest && *rest > 1e-9 ? ", elsewhere FoS " + kit::fmtValue(SeD / *rest, 3)
                                             : std::string()) + ")";
        }
      } else if (!s.resultSummary.empty()) {
        const auto &sm = s.resultSummary;
        // A marked value carries the value elsewhere with it.
        const auto rest = [&](const char *key, const auto &text) {
          if (!loosenote::affected(sm, key)) return std::string();
          const auto value = loosenote::elsewhere(sm, key);
          return std::string(" (") + loosenote::words(sm, key).where +
                 (value ? ", elsewhere " + text(*value) : std::string()) + ")";
        };
        const auto mpa = [](double v) { return kit::fmtQuantity(v, "MPa", 3); };
        const auto mm = [](double v) { return kit::fmtQuantity(v, "mm", 3); };
        s.summary = "Max von Mises " + mpa(sm.value("max_von_mises_mpa", 0.0)) +
                    rest("max_von_mises_mpa", mpa) + " \xc2\xb7 max displacement " +
                    mm(sm.value("max_disp_mm", 0.0)) + rest("max_disp_mm", mm) +
                    " \xc2\xb7 ";
        const std::string noFos = loosenote::noSafetyFactor(sm);
        double along = 0.0;  // of a core, ply or wrinkling facing, which min_fos leaves out
        const bool haveAlong = finiteNumber(sm, "directional_fos", along);
        if (haveAlong) s.summary += "FoS of the layers " + factorText(along) + (noFos.empty() ? " \xc2\xb7 " : "");
        s.summary += haveAlong && !noFos.empty() ? std::string()
                     : !noFos.empty()          ? "min FoS " + noFos
                     : yieldedShare(s) > 0.0 ? kit::fmtValue(100.0 * yieldedShare(s), 3) + " % of the part yields"
                     : !draftNote(s).empty() ? std::string("coarse mesh, no safety factor")
                                             : "min FoS " + factorText(sm.value("min_fos", 0.0)) +
                                                   rest("min_fos", factorText);
      }
      s.hasResult = true;
      st.addLog("[sim] FEA done: " + s.summary);
      showSolvedField(st, s, res,
                      s.type == StudyType::Modal     ? shapeChunk(s.type, firstShape(s)).c_str()
                      : s.type == StudyType::Fatigue &&
                              loosenote::noSafetyFactor(s.resultSummary).empty()
                          ? "fatigue_fos"
                                                     : "von_mises",
                      uiActive);
    }
    if (uiActive) {
      // An adaptive static run only "completed" if the error target it was given was actually
      // reached. The Results panel reads "Target met: No" straight off these same flags, so a
      // teal "Adaptive static FEA complete" in the status bar would contradict it. Unmet, or an
      // adapt envelope that never reported a target at all, both go out amber.
      bool adaptUnproven = false;
      switch (s.type) {
      case StudyType::Static:
        if (!draftNote(s).empty()) {
          adaptUnproven = true;
          st.status = "Solved on a coarse mesh: no safety factor";
        } else if (!s.adaptEnabled) {
          st.status = "Static FEA complete";
        } else if (s.adaptEtaTargetMet) {
          st.status = "Adaptive static FEA complete (error target met)";
        } else {
          adaptUnproven = true;
          if (s.adaptPasses.empty())
            st.status = "Adaptive static FEA finished; error target not reported";
          else if (s.adaptStopReason.empty())
            st.status = "Adaptive static FEA stopped; error target not met";
          else
            st.status = "Adaptive static FEA stopped (" + s.adaptStopReason +
                        "); error target not met";
        }
        break;
      case StudyType::Contact:
        st.status = "Contact analysis complete";
        break;
      case StudyType::Modal:
        st.status = "Modal analysis complete";
        break;
      case StudyType::Fatigue:
        st.status = "Fatigue analysis complete";
        break;
      case StudyType::ThermalFea:
        st.status = "Thermal FEA complete";
        break;
      case StudyType::Buckling:
        st.status = "Linear buckling complete";
        break;
      default:
        break;
      }
      if (isStaticFamily(s.type) || s.type == StudyType::Modal ||
          s.type == StudyType::Fatigue || s.type == StudyType::ThermalFea ||
          s.type == StudyType::Buckling)
        st.statusKind = adaptUnproven ? 1 : 0;
    }
    // Cache the summary into the document so it reopens with the last-run
    // headline.
    persist(st, ownerDocId, s);
    node_ = SimNode::Results;
  }
}

// ---------------------------------------------------------------- thermal FEA
// run (conduction)

void SimManager::runThermalFea(AppState &st, Study &s) {
  if (!st.simClient || !st.docMirror.hasDoc())
    return;
  if (s.fixtures.picks.empty() && s.loads.empty()) {
    st.toast(ui::ToastLevel::Warn,
             "Add a thermal boundary condition before running");
    return;
  }
  auto prep = std::make_shared<StaticModalPrep>();
  prep->type = s.type;
  const nlohmann::json own = heatSettings(s);
  prep->thermalMaterial = own["material"];
  prep->thermFixTempC = s.thermFixTempC;
  if (own.contains("transient")) prep->thermalTransient = own["transient"];
  beginExportPrep(st, s, prep);
}

// ---------------------------------------------------------------- frequency
// response

void SimManager::runFreqResponse(AppState &st, Study &s) {
  // Stage 1: the ordinary modal eigen solve on the SimClient
  // (runStaticOrModal's non- static branch launches sim_run_modal). Stage 2
  // (the modal-superposition post) fires from tick's completion handler ->
  // postFreqResponse.
  runStaticOrModal(st, s);
}

void SimManager::postFreqResponse(AppState &st, Study &s,
                                  const nlohmann::json &modalRes,
                                  const std::string &docId) {
  s.hasResult = false;
  const auto prep = staticModalPrep_;
  auto failNow = [&](std::string message) {
    if (staticModalPrep_ == prep)
      staticModalPrep_.reset();
    s.summary = std::move(message);
    persist(st, docId, s);
    st.addLog("[sim] " + s.summary);
    if (simOriginActive(st, this, docId)) {
      st.status = s.summary;
      st.statusKind = 2;
      st.toast(ui::ToastLevel::Error, s.summary);
    }
  };
  if (!prep || prep->docId != docId || prep->studyId != s.id ||
      !nativeSourceCurrent(st, docId, prep->sourceGeometryKey, prep->sourceMutationGen) ||
      savedresult::setup(studyToJson(s)) != savedresult::setup(prep->canonical)) {
    failNow("Vibration result discarded: the part or study setup changed. Run again.");
    return;
  }
  const auto &record = prep->canonical;
  if (!modalRes.contains("mode_shapes") ||
      !modalRes["mode_shapes"].is_array() || modalRes["mode_shapes"].empty() ||
      !modalRes.contains("freqs_hz") || !modalRes["freqs_hz"].is_array() ||
      modalRes["freqs_hz"].empty()) {
    failNow("Vibration: modal solve returned no usable mode shapes");
    return;
  }
  const int modalNodes = modalRes.value("n_nodes", 0);
  const size_t expectedShapeValues =
      modalNodes > 0
          ? modalRes["freqs_hz"].size() * (size_t)modalNodes * 3u
          : 0u;
  bool finiteModalInput =
      expectedShapeValues > 0 &&
      modalRes["mode_shapes"].size() == expectedShapeValues;
  for (const auto &v : modalRes["freqs_hz"])
    finiteModalInput =
        finiteModalInput && v.is_number() &&
        std::isfinite(v.is_number() ? v.get<double>() : 0.0) &&
        (v.is_number() ? v.get<double>() >= 0.0 : false);
  for (const auto &v : modalRes["mode_shapes"])
    finiteModalInput =
        finiteModalInput && v.is_number() &&
        std::isfinite(v.is_number() ? v.get<double>() : 0.0);
  if (!finiteModalInput) {
    failNow("Vibration: modal basis dimensions or values are invalid");
    return;
  }
  const Shake shake = shakeOf(record);
  nlohmann::json params = {
      {"freqs_hz", modalRes["freqs_hz"]},
      {"mode_shapes", modalRes["mode_shapes"]},
      {"participation", modalRes.value("participation", nlohmann::json::array())},
      {"steady_shape", modalRes.value("steady_shape", nlohmann::json())},
      {"n_nodes", modalRes.value("n_nodes", 0)},
      {"more_steady_shapes", modalRes.value("more_steady_shapes", nlohmann::json::array())},
      {"excitation_dir", shake.direction},
      {"zeta", shake.damping},
      {"base_accel_g", shake.accelG},
  };
  if (modalRes.contains("force_participation")) params["force_participation"] = modalRes["force_participation"];
  nlohmann::json shaking = modalRes.value("shaking", nlohmann::json::object());
  for (const char *kind : {"sine", "random", "shock"})
    if (shaking.contains(kind))
      for (const char *field : {"von_mises", "movement"}) shaking[kind].erase(field); // in the overlay
  params["shaking"] = shaking;
  for (const auto &place : shaking.value("response_at", nlohmann::json::array())) params["at_nodes"].push_back(place.value("node", 0));
  copyNativeKeys(params, record,
                 {"zeta", "base_accel_g",
                  "sweep_hz", "sine_levels", "psd_breakpoints", "vibration_spec", "damping_levels"});
  advRunning_ = true;
  advRunningStudyId_ = s.id;
  advStage_ = "Post-processing (modal superposition)";
  s.summary = "Post-processing (modal superposition)\xe2\x80\xa6";
  const std::string sid = s.id;
  nlohmann::json modalEvidence = nlohmann::json::object();
  copyNativeKeys(modalEvidence, modalRes,
                 {"provenance", "mesh_quality", "input_hash", "warnings", "overlay_aicm", "bolts", "joint",
                  "mesh_error_percent", "ranges"});
  st.rpc.call(
      "sim_freq_response", params,
      [this, &st, sid, docId, prep, modalEvidence = std::move(modalEvidence),
       shaking = std::move(shaking)](const core::RpcResult &r) {
        advRunning_ = false;
        if (staticModalPrep_ == prep)
          staticModalPrep_.reset();
        for (auto &stu : studies_) {
          if (stu.id != sid)
            continue;
          auto fail = [&](std::string message) {
            stu.hasResult = false;
            stu.summary = std::move(message);
            persist(st, docId, stu);
            st.addLog("[sim] " + stu.summary);
            if (simOriginActive(st, this, docId)) {
              st.status = stu.summary;
              st.statusKind = 2;
              st.toast(ui::ToastLevel::Error, stu.summary);
            }
          };
          if (!nativeSourceCurrent(st, docId, prep->sourceGeometryKey, prep->sourceMutationGen) ||
              savedresult::setup(studyToJson(stu)) != savedresult::setup(prep->canonical)) {
            fail("Vibration result discarded: the part or study setup changed. Run again.");
            return;
          }
          if (!r.ok || !r.result.is_object() ||
              !simJsonBool(r.result, "ok", false)) {
            fail("Vibration post failed: " +
                 (r.ok && r.result.is_object()
                      ? simJsonText(r.result, "error", "reason", "worker error")
                      : (r.err.empty() ? std::string("worker error")
                                       : r.err)));
            return;
          }
          stu.frSweep.clear();
          stu.frAccel.clear();
          if (!r.result.contains("harmonic") ||
              !r.result["harmonic"].is_object()) {
            fail("Vibration post failed: no harmonic response returned");
            return;
          }
          const auto &hm = r.result["harmonic"];
          const auto sweep =
              hm.value("sweep_hz", nlohmann::json::array());
          const auto accel =
              hm.value("accel_g", nlohmann::json::array());
          if (!sweep.is_array() || !accel.is_array() || sweep.empty() ||
              sweep.size() != accel.size()) {
            fail(
                "Vibration post failed: response arrays are empty or mismatched");
            return;
          }
          for (size_t i = 0; i < sweep.size(); ++i) {
            if (!sweep[i].is_number() || !accel[i].is_number() ||
                !std::isfinite(sweep[i].get<double>()) ||
                !std::isfinite(accel[i].get<double>()) ||
                sweep[i].get<double>() < 0.0 ||
                accel[i].get<double>() < 0.0 ||
                (i > 0 &&
                 sweep[i].get<double>() <= sweep[i - 1].get<double>())) {
              fail("Vibration post failed: response values are invalid or "
                   "frequencies are not increasing");
              return;
            }
            stu.frSweep.push_back((float)sweep[i].get<double>());
            stu.frAccel.push_back((float)accel[i].get<double>());
          }
          double peakAccel = 0.0, peakFreq = 0.0;
          if (!finiteNumber(hm, "peak_accel_g", peakAccel) ||
              !finiteNumber(hm, "peak_freq_hz", peakFreq) ||
              peakAccel < 0.0 || peakFreq < stu.frSweep.front() ||
              peakFreq > stu.frSweep.back()) {
            fail("Vibration post failed: peak response is invalid");
            return;
          }
          stu.advResult = r.result;
          stu.advResult["modal_evidence"] = modalEvidence;
          stu.advResult["shaking"] = shaking;
          copyNativeKeys(stu.advResult, modalEvidence, {"bolts", "joint", "ranges"});
          stu.advisor = parseAdvisor(r.result);
          stu.warnings = savedresult::warnings(modalEvidence);
          if (const std::string band = r.result.value("band_warning", std::string()); !band.empty())
            stu.warnings.push_back("vibration_band: " + band);
          const vibration::Limits limits = vibration::limits(r.result.value("verdict", nlohmann::json()));
          const vibration::Strength strength = vibration::strength(shaking);
          stu.summary = (strength.fos ? "Safety factor " + factorText(*strength.fos) + " \xc2\xb7 " : "") +
                        "Peak " + kit::fmtValue(peakAccel, 3) + " g at " +
                        kit::fmtQuantity(peakFreq, "Hz", 4) + " \xc2\xb7 " +
                        (limits.text.empty() ? "" : limits.text + " \xc2\xb7 ") +
                        simJsonText(r.result, "damping_assumption", "damping_assumption", "assumed damping");
          stu.hasResult = true;
          double most = -1.0; // first the one that stresses the part most
          std::string strongest;
          for (const char *kind : {"sine", "random", "shock"})
            if (double v = 0.0; shaking.contains(kind) && finiteNumber(shaking[kind], "max_von_mises_mpa", v) && v > most)
              most = v, strongest = std::string("shaking_") + kind;
          if (!strongest.empty())
            showSolvedField(st, stu, modalEvidence, strongest.c_str(), simOriginActive(st, this, docId));
          persist(st, docId, stu);
          node_ = SimNode::Results;
          st.addLog("[sim] frequency response done: " + stu.summary);
          if (simOriginActive(st, this, docId)) {
            st.status = "Vibration response complete";
            st.statusKind = 0;
          }
          return;
        }
      },
      60000);
}

} // namespace ui
