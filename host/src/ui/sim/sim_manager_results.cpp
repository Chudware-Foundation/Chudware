// SimManager results: result overlays, view sync/restore, result controls, advisor, provenance.
#include "sim_manager_internal.h"
#include "sim_common.h"
#include "sim_film.h"
#include "sim_scene.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <map>
#include <numeric>
#include <tuple>

#include "../../renderer.h"
#include "../legend.h"
#include "../legend_layout.h"
#include "../ui_audit.h"
#include "../viewport_panel.h"
#include "loose_note.h"
#include "vibration_limits.h"
#include "util/aicm_handoff.h" // is_shm_uri — overlay paths are aicm-shm:// handoff URIs, not files

namespace ui {

// A mesher the advisor may recommend that Chudware's solve path cannot actually run. Chudware
// solves tets; a polyhedral / VEM recommendation is reported as advice that was NOT executed.
static bool advisorMesherIsPolyhedral(const std::string &mesher) {
  std::string m;
  m.reserve(mesher.size());
  for (char c : mesher)
    m.push_back((char)std::tolower((unsigned char)c));
  return m.find("poly") != std::string::npos || m.find("vem") != std::string::npos ||
         m.find("hedral") != std::string::npos;
}

namespace {

// True if a flow result actually carries `chunk` (from the worker's
// scalar_fields). An empty list means a legacy result with unknown fields —
// show everything rather than hide all.
static bool flowFieldPresent(const std::vector<std::string> &fields,
                             const char *chunk) {
  if (fields.empty())
    return true;
  for (const auto &f : fields)
    if (f == chunk)
      return true;
  return false;
}

// Bring the renderer and legend in line with st.colormapOn and the active field.
void applyColormapToggle(AppState &st) {
  result_ramp::Display display;
  display.reversed = lowIsBad(st.activeScalarField);
  st.legendMaxOpen = false;
  if (st.renderer) {
    st.renderer->setColormapMode(st.colormapOn, display);
    // Safety factors are stored as they are, so a probe gives the real number. The colours answer
    // "does it hold, and with how much margin": one flat colour below 1, the ramp from 1 to 5, and
    // "5+" for the rest. A life of 10^6 cycles is the engine's run-out value, so it reads "6+".
    constexpr float kFosTop = 5.0f;
    float lo = 0.0f, hi = 0.0f;
    if (display.reversed && st.renderer->scalarRange(lo, hi)) {
      const bool life = st.activeScalarField == "life_log10";
      st.legendMaxOpen = life ? hi >= 6.0f : hi >= kFosTop;
      if (!life) {
        display.fixedRange = true;
        display.min = 0.0f;
        display.max = kFosTop;
        display.failBelow = 1.0f;
        st.legendValueScale = 1.0f;
        st.renderer->setColormapMode(st.colormapOn, display);
      }
    }
  }
  st.legendOn = st.colormapOn && st.docMeshHasScalar;
}
} // namespace

// ---------------------------------------------------------------- result field
// reload / mesh preview

void SimManager::applyResultField(AppState &st, Study &s) {
  probeMeshGeneration_ = 0;
  probingStudyId_.clear();
  probePressed_ = false;
  if (s.overlayPath.empty() || !st.renderer)
    return;
  // The overlay is normally an aicm-shm:// handoff URI (published to /dev/shm
  // by the engine and resolved through aicm_handoff::map inside loadAicmFile) —
  // NOT a filesystem path. Only a fallback temp .aicm is a real file.
  // std::filesystem::exists() on a shm URI is always false, so guarding every
  // overlay with it silently dropped the whole result (colormap + deform) on
  // every solve. Precheck existence ONLY for genuine file paths; shm URIs go
  // straight to the loader, which reports a clean error if the segment was
  // reclaimed.
  if (!chudware::aicm_handoff::is_shm_uri(s.overlayPath)) {
    std::error_code ec;
    if (!std::filesystem::exists(s.overlayPath, ec)) {
      st.addLog("[sim] overlay file missing (re-run to regenerate): " +
                s.overlayPath);
      return;
    }
  }
  // activeScalarField is shared across studies. Restore a compatible field on a
  // switch so a fallback mesh never gets the previous study's label or units.
  const auto supports = [&](const auto &fields) {
    return std::any_of(std::begin(fields), std::end(fields), [&](const ResultField &field) {
      return st.activeScalarField == field.chunk;
    });
  };
  if (isStaticFamily(s.type) &&
      (!supports(kStaticFields) || !hasYieldField(s, st.activeScalarField) ||
       (lowIsBad(st.activeScalarField) &&
        (!draftNote(s).empty() || !loosenote::noSafetyFactor(s.resultSummary).empty()))))
    st.activeScalarField = "von_mises";
  else if (s.type == StudyType::Fatigue && !supports(kFatigueFields))
    st.activeScalarField = loosenote::noSafetyFactor(s.resultSummary).empty() ? "fatigue_fos"
                                                                              : "von_mises";
  else if ((s.type == StudyType::Modal || s.type == StudyType::Buckling) &&
           (!shapeModeOf(st.activeScalarField) ||
            st.activeScalarField !=
                shapeChunk(s.type, shapeModeOf(st.activeScalarField))))
    st.activeScalarField = shapeChunk(s.type, firstShape(s));
  else if (s.type == StudyType::FreqResponse && !supports(kShakingFields))
    st.activeScalarField = "shaking_sine";
  else if (s.type == StudyType::ThermalFea && st.activeScalarField != "temperature_peak")
    st.activeScalarField = "temperature";
  else if (isFlowFamily(s.type) && (!supports(kFlowFields) ||
           !flowFieldPresent(s.flowFields, st.activeScalarField.c_str())))
    st.activeScalarField = (s.type == StudyType::Thermal || s.flowThermal)
                                ? "temperature" : "pressure_cp";
  // Seed display state BEFORE the mesh load: commitDocMeshFromParsed reads
  // activeScalarField at commit, and setMeshes re-applies a standing nonzero
  // deformScale_.
  st.colormapOn = true;
  applyColormapToggle(st);
  // Prefer a standing auto scale so async commit (WASM) lands deformed without
  // a second pass.
  if (st.renderer && st.dispScaleHint > 0)
    st.renderer->setDeformScale(st.dispScaleHint);
#ifdef __EMSCRIPTEN__
  // Main/GL thread must not sync-fetch AICM (wedges ASYNCIFY). Loader pthread +
  // drain commits.
  pendingOverlayStudyId_ = s.id;
  st.loadDocMeshAsync(s.overlayPath, /*renderOnly=*/false, /*cacheAsModel=*/false);
#else
  std::string err;
  // Full scalar/displacement load, but never replace the editable model's CPU/GPU cache.
  if (!st.loadDocMesh(s.overlayPath, err, /*renderOnly=*/false, /*cacheAsModel=*/false)) {
    if (!err.empty())
      st.addLog("[sim] overlay reload failed: " + err);
    return;
  }
  finishResultOverlay(st, s);
#endif
}

bool SimManager::showResultField(AppState &st, const std::string &chunk) {
  if (sel_ < 0 || sel_ >= (int)studies_.size() || !studies_[sel_].hasResult ||
      studies_[sel_].overlayPath.empty())
    return false;
  st.activeScalarField = chunk;
  // The velocity is drawn by the slices.
  if (isFlowFamily(studies_[sel_].type)) flowShowSlices_ = chunk == "velocity";
  applyResultField(st, studies_[sel_]);
  return st.activeScalarField == chunk && st.docMeshHasScalar;
}

void SimManager::finishResultOverlay(AppState &st, Study &s) {
  if (!st.renderer)
    return;
  extreme_ = {};
  // A field this result does not hold is said to be missing. Another field never stands in for it.
  // The velocity of a flow is shown by its lines, with one scale. The body stays plain: the speed
  // beside its surface has another range.
  const bool velocity = isFlowFamily(s.type) && st.activeScalarField == "velocity";
  const bool missing = !velocity && !st.docMeshFields.empty() &&
      std::find(st.docMeshFields.begin(), st.docMeshFields.end(), st.activeScalarField) ==
          st.docMeshFields.end();
  if (missing) {
    std::string name, unused;
    double scale = 1.0;
    fieldMeta(st, st.activeScalarField, name, unused, scale);
    st.docMeshHasScalar = false;
    st.toast(ToastLevel::Warn, name + " is not in this result. Run the study again to get it.");
  }
  st.colormapOn = !missing && !velocity;
  applyColormapToggle(st);
  probeMeshGeneration_ = st.renderer->meshGeneration();
  // Show the deformed shape at the auto (visible) scale EVERY time the result
  // is (re)applied — not only on a fresh solve. clearResultOverlay() zeroes the
  // renderer's deformScale_ whenever the overlay is hidden (tab/workspace
  // switch, node change), and setMeshes re-applies only a *nonzero* standing
  // scale — so without this a re-shown result would load correctly colored but
  // perfectly FLAT. This is the single apply path, so the fresh-solve
  // completion no longer sets it separately.
  if (st.docMeshHasDisp && st.renderer)
    st.renderer->setDeformScale(st.dispScaleHint > 0 ? st.dispScaleHint : 1.0f);
  st.addLog(std::string("[sim] result view applied: deformed=") +
            (st.docMeshHasDisp ? "yes" : "no") +
            " scale=" + std::to_string(st.dispScaleHint));
  std::string label, unit;
  double fromSI = 1.0;
  fieldMeta(st, st.activeScalarField, label, unit, fromSI);
  if (s.type == StudyType::Topology && !s.topoFieldLabel.empty()) {
    // Topology overlays name their own chunks and units (run artifact descriptors).
    label = s.topoFieldLabel;
    unit = s.topoFieldUnit;
    fromSI = s.topoFieldFromSI;
  }
  st.legendTitle = label;
  st.legendUnits = unit;
  float vmin = 0, vmax = 1;
  if (st.renderer->scalarRange(vmin, vmax)) {
    // Legend min/max are display labels only — the colormap maps the raw SI
    // values, so scaling the labels into the active unit system is purely
    // cosmetic and keeps the gradient correct.
    st.legendMin = (float)(vmin * fromSI);
    st.legendMax = (float)(vmax * fromSI);
  }
  const bool lowest = lowIsBad(st.activeScalarField);
  // Fatigue compares with the endurance limit: below 1 the part has a finite life. The static
  // factors compare with yield.
  st.legendNote = !lowest ? "" : st.activeScalarField == "life_log10" ? "Reversed: the critical end is on top"
                  : st.activeScalarField == "fatigue_fos" ? "Dark red, below 1: limited life"
                                                          : "Dark red, below 1: yields";
  Vec3 at, shift;
  float extreme = 0.0f;
  if (!isFlowFamily(s.type) && s.type != StudyType::Topology &&
      !shapeModeOf(st.activeScalarField) && !missing &&
      st.renderer->scalarExtreme(st.activeScalarField, lowest, at, shift, extreme)) {
    extreme_.present = true;
    extreme_.position = {at.x, at.y, at.z};
    extreme_.displacement = {shift.x, shift.y, shift.z};
    extreme_.value = extreme;
    extreme_.text = std::string(lowest ? "Lowest " : "Highest ") +
                    kit::fmtQuantity(extreme * fromSI, unit.c_str(), 4);
  }
  // The scale runs up to a value that is not the part's own: say so, with the value elsewhere.
  loosenote::FieldKey loose = loosenote::fieldKey(st.activeScalarField);
  const std::string shaken = st.activeScalarField.rfind("shaking_", 0) == 0 ? st.activeScalarField.substr(8) : "";
  const bool ofShaking = !shaken.empty() && s.advResult.contains("shaking") && s.advResult["shaking"].contains(shaken);
  const nlohmann::json &resultSummary =
      ofShaking ? s.advResult["shaking"][shaken]
      : s.type == StudyType::ThermalFea && s.advResult.contains("summary") ? s.advResult["summary"]
                                                                          : s.resultSummary;
  if (ofShaking && resultSummary.value("max_von_mises_raw_mpa", 0.0) > 1.0001 * resultSummary.value("max_von_mises_mpa", 0.0))
    loose = {}; // the highest value in the picture lies beside a support
  if (s.type == StudyType::ThermalFea && st.activeScalarField == "temperature")
    loose = {resultSummary.contains("final_max_temp_c") ? "final_max_temp_c" : "max_temp_c", 1.0};
  const bool fatigueLoose = s.type == StudyType::Fatigue &&
                            loosenote::affected(resultSummary, "crit_sigma_a");
  if (fatigueLoose || (*loose.key && loosenote::affected(resultSummary, loose.key))) {
    const char *where =
        loosenote::words(resultSummary, fatigueLoose ? "crit_sigma_a" : loose.key).where;
    std::string note = std::string(lowest ? "Lowest" : "Highest") + ": " + where;
    std::optional<double> rest =
        st.activeScalarField == "temperature"
            ? loosenote::elsewhere(resultSummary, loose.key)
            : loosenote::legendElsewhere(resultSummary, st.activeScalarField);
    if (fatigueLoose) {
      loose.factor = 0.0;
      if (st.activeScalarField == "fatigue_fos") {
        double se = 0.0;
        const auto sa = loosenote::fatigueElsewhere(resultSummary, "goodman");
        if (sa && *sa > 0.0 && finiteNumber(resultSummary, "se_corrected_mpa", se)) {
          rest = std::min(15.0, se / *sa);
          loose.factor = 1.0;
        }
      }
    }
    if (rest && loose.factor > 0.0)
      note += "\nElsewhere: " + kit::fmtQuantity(*rest * loose.factor * fromSI, unit.c_str(), 4);
    st.legendNote += (st.legendNote.empty() ? "" : "\n") + note;
    if (extreme_.present) extreme_.text += std::string(" (") + where + ")";
  }
  if (const int mode = shapeModeOf(st.activeScalarField)) {
    const std::string relative = "Relative amplitude (no unit)";
    st.legendNote = relative;
    double factor = 0.0;
    if (s.type == StudyType::Modal && mode <= (int)s.freqs.size())
      st.legendNote = kit::fmtQuantity(s.freqs[mode - 1], "Hz", 4) + "\n" + relative;
    else if (s.type == StudyType::Buckling && s.advResult.contains("modes") &&
             mode <= (int)s.advResult["modes"].size() &&
             finiteNumber(s.advResult["modes"][mode - 1], "load_factor", factor))
      st.legendNote = "Load factor " + kit::fmtValue(factor, 4) + "\n" + relative;
  }
}

std::string SimManager::advisorStatusLine() const {
  if (sel_ < 0 || sel_ >= (int)studies_.size())
    return {};
  const Study &s = studies_[sel_];
  const SimAdvisor &a = s.advisor;
  if (!a.present)
    return {};
  std::string out = "Setup advisor ";
  if (a.budgetRefusal)
    out += "declined (over budget)";
  else if (a.vetoed)
    out += "overruled";
  else if (a.applied)
    out += "applied";
  else if (a.available)
    out += "available, not applied";
  else
    out += "unavailable";
  // Chudware's solve path is fixed-stride tet-only, so a hybrid/VEM family
  // recommendation is reported as advice rather than claimed as executed.
  if (!a.mesher.empty() && advisorMesherIsPolyhedral(a.mesher))
    out += " \xc2\xb7 polyhedral mesh advice not used (tetrahedra only)";
  if (SimAdvisor::has(a.oodDistance) && a.oodDistance > 1.0)
    out += " \xc2\xb7 unusual model for the advisor";
  return out;
}

// ---------------------------------------------------------------- tick (drain,
// owner-gated)

void SimManager::clearResultOverlay(AppState &st) {
  probingStudyId_.clear();
  probeMeshGeneration_ = 0;
  probePressed_ = false;
  st.colormapOn = false;
  st.legendOn = false;
  st.legendNote.clear();
  st.legendMaxOpen = false;
  st.docMeshHasScalar = false;
  st.docMeshHasDisp = false;
  clearMeshPreview();
  pendingOverlayStudyId_.clear();
  if (st.renderer) {
    st.renderer->setColormapMode(false);
    st.renderer->setDeformScale(0.0f);
  }
  // Close the logical result view; restoreModelMesh also restores editable geometry/picking.
  // Document switches install the entering model themselves. Keep the per-document motion
  // base cache so a later scrub cannot upload an empty assembly.
  resultShown_ = false;
  shownStudyId_.clear();
}

void SimManager::restoreModelMesh(AppState &st) {
  restoreMotionHighlight(st);
  clearResultOverlay(st);
  if (!st.docMirror.hasDoc())
    return;
  st.clearSelection();
  const auto generation = ++modelRestoreGeneration_;
  const std::string docId = st.docMirror.docId();
  const int revision = st.docMirror.revision();
  auto *session = st.activeSession();
  // Restore picking and geometry together. A result mesh has no editable B-rep face IDs.
  if (session && session->cachedRevision == revision &&
      session->cachedMirror.docId == docId && session->cachedDocMesh) {
    std::string err;
    if (st.bindCachedDocMesh(*session, err))
      return;
  }
  st.rpc.call("doc_activate", {{"doc_id", docId}, {"origin", "system"}},
              [this, &st, docId, revision, generation](const core::RpcResult &r) {
    if (generation != modelRestoreGeneration_ || !simOriginActive(st, this, docId) || resultShown_)
      return;
    if (st.docMirror.revision() != revision) {
      // The document moved on meanwhile, as when a study is added: ask again, or the model would
      // stay without the faces that supports and loads are picked on.
      if (!st.docMeshAnalysisOwner.lock()) restoreModelMesh(st);
      return;
    }
    if (!r.ok || !r.result.is_object() || r.result.contains("code")) {
      st.addLog("[sim] restore model mesh failed: " +
                simJsonText(r.result, "message", "error", r.err));
      return;
    }
    std::string aicm, err;
    const bool adopted = st.docMirror.adoptActivateResponse(docId, r.result, aicm, err);
    if (adopted && !aicm.empty())
      st.loadDocMeshAsync(aicm);
    else
      st.addLog("[sim] restore model mesh failed: " + err);
  }, 60000);
}

void SimManager::syncResultView(AppState &st) {
  // Show the result overlay ONLY while the user is in the Simulate WORKSPACE
  // and the selected study's Results node is up. Any other focus — a different
  // sub-node, a different study, or switching to the Model / Manufacture /
  // Drawing / Electronics workspace — restores the editable model so the part
  // can be edited (the FEA result mesh has no pickable faces).
  //
  // NB: gate on activeWorkspace, NOT leftPaneTab. leftPaneTab==LP_Simulation
  // persists after the user clicks away to another workspace tab (title_bar
  // only flips activeWorkspace), so keying off it left the deformed overlay
  // stuck on the Modeling viewport. activeWorkspace is what the workspace tabs
  // actually set, so it hides/restores correctly on every workspace switch.
  const bool valid = sel_ >= 0 && sel_ < (int)studies_.size();
  const bool onSimWs = st.activeWorkspace == AppState::Workspace::Simulate;
  if (motionHighlightPose_ &&
      (!valid || studies_[sel_].id != motionHighlightStudyId_ ||
       !onSimWs || node_ != SimNode::Results))
    restoreMotionHighlight(st);
  if (valid && studies_[sel_].type == StudyType::Motion &&
      studies_[sel_].motionHasResult &&
      studies_[sel_].motionSourceRevision != st.docMirror.revision()) {
    auto &motion = studies_[sel_];
    if (!sameMotionSource(motion.motionSource, st.docMirror.tree())) {
      invalidateMotion(motion);
      motion.summary = "Assembly changed. Run Motion again before playing or checking clearance.";
    }
    motion.motionSourceRevision = st.docMirror.revision();
  }

  // Motion studies manage the viewport via applyMotionFrame (setMeshes); they
  // don't use the overlay path. Re-apply the current frame on a real view transition because
  // leaving Results restored the editable base mesh while the per-document playback cache stayed.
  const bool motionActive = valid && studies_[sel_].type == StudyType::Motion &&
                            studies_[sel_].motionHasResult && onSimWs &&
                            node_ == SimNode::Results;
  if (motionActive) {
    Study &motion = studies_[sel_];
    if (!resultShown_ || shownStudyId_ != motion.id) {
      applyMotionFrame(st, motion, motion.motionFrame);
      motion.motionLastTick = -1.0;
    }
    resultShown_ = true;
    shownStudyId_ = motion.id;
    return;
  }

  // A solved board has no study record; its surface is shown like that of a thermal study.
  const std::string board = onSimWs ? boardOverlay() : std::string();
  if (!board.empty()) {
    const std::string id = "board:" + board;
    if (!resultShown_ || shownStudyId_ != id) {
      Study shown;
      shown.type = StudyType::ThermalFea;
      shown.id = id;
      shown.overlayPath = board;
      applyResultField(st, shown);
      if (st.renderer && st.renderer->modelRadius() > 0.0f) {  // another object than the one framed
        const Vec3 middle = st.renderer->modelCenter();
        const float half = st.renderer->modelRadius() / std::sqrt(3.0f);
        const float at[3] = {middle.x, middle.y, middle.z};
        for (int k = 0; k < 3; ++k) {
          st.zoomToBBoxMin[k] = at[k] - half;
          st.zoomToBBoxMax[k] = at[k] + half;
        }
        st.zoomToBBoxRequested = true;
      }
      resultShown_ = true;
      shownStudyId_ = id;
    }
    return;
  }

  // A contact study solves two blocks that reach above the part: bring both into view once.
  static std::string framedContact;
  if (!valid || !onSimWs || studies_[sel_].type != StudyType::Contact) {
    if (!framedContact.empty()) st.fitViewOnNextMeshCommit = true;  // back to the part alone
    framedContact.clear();
  } else if (framedContact != studies_[sel_].id && !resultShown_) {
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (const auto &c : collectConditions(st))
      for (std::size_t i = 0; i < c.outline.size(); ++i) {
        lo[i % 3] = std::min(lo[i % 3], c.outline[i]);
        hi[i % 3] = std::max(hi[i % 3], c.outline[i]);
      }
    if (lo[0] <= hi[0]) {
      std::copy(lo, lo + 3, st.zoomToBBoxMin);
      std::copy(hi, hi + 3, st.zoomToBBoxMax);
      st.zoomToBBoxRequested = true;
      framedContact = studies_[sel_].id;
    }
  }

  const bool wantShow = valid && onSimWs && node_ == SimNode::Results &&
                        studies_[sel_].hasResult &&
                        !studies_[sel_].overlayPath.empty();
  if (wantShow) {
    if (!resultShown_ || shownStudyId_ != studies_[sel_].id) {
      applyResultField(st, studies_[sel_]);
      resultShown_ = true;
      shownStudyId_ = studies_[sel_].id;
    }
  } else if (resultShown_) {
    restoreModelMesh(st);
    resultShown_ = false;
    shownStudyId_.clear();
  }
}

namespace {

// Collapsible kit card whose open state lives in the enclosing window's ImGui storage (collapsed
// by default unless `defaultOpen`), so a disclosure needs no SimManager member. Always pair with
// kit::cardEnd().
bool disclosureCardBegin(const char *id, const char *title,
                         const char *icon = nullptr, bool defaultOpen = false) {
  ImGuiStorage *store = ImGui::GetStateStorage();
  ImGui::PushID(id);
  const ImGuiID key = ImGui::GetID("disclosure_open");
  ImGui::PopID();
  bool open = store->GetBool(key, defaultOpen);
  const bool body = kit::cardBegin(id, title, icon, &open);
  store->SetBool(key, open);
  return body;
}

// One chip of the headline outcome card: a plain status chip (empty value) or a key/value chip.
struct OutcomeChip {
  std::string label;
  std::string value;
  kit::Tone tone = kit::Tone::Neutral;
  const char *tip = nullptr;
};

// Results headline (standard §5): status glyph + chips on ONE wrapping line + a one-line verdict.
void drawOutcomeCard(kit::Status status, const std::vector<OutcomeChip> &chips,
                     const std::string &verdict) {
  if (kit::cardBegin("outcome")) {
    kit::chipFlowBegin("outcome_chips");
    kit::chipFlowItem(ImGui::GetTextLineHeight());
    kit::statusGlyphInline(status);
    for (const OutcomeChip &c : chips) {
      if (c.value.empty())
        kit::flowChip(c.label.c_str(), c.tone, c.tone != kit::Tone::Neutral,
                      c.tip);
      else
        kit::flowValueChip(c.label.c_str(), c.value.c_str(), c.tone, c.tip);
    }
    kit::chipFlowEnd();
    if (!verdict.empty())
      ImGui::TextWrapped("%s", verdict.c_str());
  }
  kit::cardEnd();
}

void addElementsChip(std::vector<OutcomeChip> &chips, const Study &s) {
  if (s.nElems > 0)
    chips.push_back({groupedCount((uint64_t)s.nElems) + " elements", "",
                     kit::Tone::Neutral, "Elements in the solved mesh."});
}

// Collapsed "Mesh & solver" disclosure: what the solver actually ran (transparency).
void drawMeshSolverCard(const Study &s) {
  if (s.nNodes <= 0 && s.nElems <= 0 && s.nDof <= 0 && s.solverNotes.empty())
    return;
  if (disclosureCardBegin("mesh_solver", "Mesh & solver", "mesh")) {
    if (s.nNodes > 0)
      kit::keyValueRowId("nodes", "Nodes",
                         groupedCount((uint64_t)s.nNodes).c_str());
    if (s.nElems > 0)
      kit::keyValueRowId("elements", "Elements",
                         groupedCount((uint64_t)s.nElems).c_str());
    if (s.nDof > 0)
      kit::keyValueRowId("dof", "Equations (DOF)",
                         groupedCount((uint64_t)s.nDof).c_str());
    for (const auto &n : s.solverNotes)
      kit::dimText(n.c_str());
  }
  kit::cardEnd();
}

std::string advisorMs(double ms) {
  return SimAdvisor::has(ms) ? kit::fmtDuration(ms / 1000.0) : std::string("n/a");
}

// ---- optional core-advisor disclosure
// Draws nothing when the result carried no advisor object. Recommendations that do not fit
// Chudware's fixed-stride tet solve contract are reported as advice, never as executed setup.
void drawAdvisorDisclosure(const Study &s) {
  const SimAdvisor &a = s.advisor;
  if (!a.present)
    return;
  if (disclosureCardBegin("advisor", "Setup advisor", "mesh_auto")) {
    const char *state = a.budgetRefusal ? "Refused: predicted cost over budget"
                        : a.vetoed      ? "Vetoed: rejected by a guard"
                        : a.applied     ? "Applied to this run's setup"
                        : a.available   ? "Available, not applied"
                                        : "No recommendation produced";
    const bool warn = a.budgetRefusal || a.vetoed || !a.available;
    kit::keyValueRowId("state", "Status", state,
                       warn ? kit::Tone::Warn : kit::Tone::Ok);
    kit::itemTooltip(
        "The advisor only proposes mesh sizing, element order and adaptation. "
        "It never chooses or performs the solve, and this card never reports "
        "solver results.");
    if (!a.mesher.empty()) {
      kit::keyValueRowId("mesher", "Recommended mesher", a.mesher.c_str());
      if (advisorMesherIsPolyhedral(a.mesher))
        kit::inlineStatus("Chudware solves fixed-stride tetrahedral meshes; "
                          "this hybrid/VEM recommendation was not executed.",
                          kit::Tone::Warn);
    }
    if (SimAdvisor::has(a.hRel))
      kit::keyValueRowId("hrel", "Relative element size",
                         kit::fmtValue(a.hRel, 3).c_str());
    if (a.order > 0)
      kit::keyValueRowId("order", "Element order",
                         a.order == 1   ? "Linear"
                         : a.order == 2 ? "Quadratic"
                                        : std::to_string(a.order).c_str());
    if (a.adaptPasses >= 0)
      kit::keyValueRowId("passes", "Adaptive passes",
                         std::to_string(a.adaptPasses).c_str());
    if (SimAdvisor::has(a.etaTarget))
      kit::keyValueRowId("eta", "Error target",
                         kit::fmtValue(a.etaTarget, 3).c_str());
    if (SimAdvisor::has(a.predictedDof))
      kit::keyValueRowId(
          "dof", "Predicted DOF",
          groupedCount((uint64_t)std::max(0.0, a.predictedDof)).c_str());
    if (SimAdvisor::has(a.predictedMeshMs))
      kit::keyValueRowId("mesh_t", "Predicted mesh time",
                         advisorMs(a.predictedMeshMs).c_str());
    if (SimAdvisor::has(a.predictedSolveMs))
      kit::keyValueRowId("solve_t", "Predicted solve time",
                         advisorMs(a.predictedSolveMs).c_str());
    if (SimAdvisor::has(a.failureProb))
      kit::keyValueRowId(
          "fail", "Predicted failure probability",
          kit::fmtQuantity(a.failureProb * 100.0,
                           kit::unitText(kit::Unit::Percent), 3)
              .c_str(),
          a.failureProb >= 0.5 ? kit::Tone::Warn : kit::Tone::Neutral);
    if (SimAdvisor::has(a.oodDistance)) {
      const bool ood = a.oodDistance > 1.0;
      const std::string v =
          kit::fmtValue(a.oodDistance, 3) + (ood ? " (out of distribution)" : "");
      kit::keyValueRowId("ood", "Distance from training data", v.c_str(),
                         ood ? kit::Tone::Warn : kit::Tone::Neutral);
      kit::itemTooltip("How far this part/setup sits from the cases the advisor "
                       "was trained on. Large values mean its predictions are "
                       "extrapolation.");
    }
    if (!a.modelRevision.empty())
      kit::keyValueRowId("model", "Advisor model", a.modelRevision.c_str(),
                         kit::Tone::Neutral, true);
    if (!a.note.empty())
      kit::dimText(a.note.c_str());
    if (!a.anyDetail())
      kit::dimText("No further detail reported.");
  }
  kit::cardEnd();
}

// A longer list of modes is cut to this many rows.
constexpr size_t kModeRows = 12;

// How much of the part each mode moves when its supports shake: the ones to design a launch or an earthquake for.
void drawMovingMass(const Study &s) {
  const auto mass = s.advResult.is_object() ? s.advResult.value("effective_mass", nlohmann::json()) : nlohmann::json();
  if (!mass.is_object() || !mass.contains("percent") || !mass.contains("sum_percent"))
    return;
  const auto cells = [](const nlohmann::json &row, bool sum) {
    std::vector<kit::MetricCell> out;
    for (size_t c = 0; c < 3 && c < row.size(); ++c) {
      const double part = row[c].is_number() ? row[c].get<double>() : 0.0;
      out.push_back({part < 0.05 ? std::string("0") : kit::fmtValue(part, part < 10.0 ? 2 : 3),
                     !sum ? kit::Tone::Neutral : part >= 90.0 ? kit::Tone::Ok : kit::Tone::Warn});
    }
    return out;
  };
  const auto &percent = mass["percent"];
  std::vector<size_t> shown(percent.size());
  std::iota(shown.begin(), shown.end(), size_t{0});
  if (shown.size() > kModeRows) {
    const auto most = [&](size_t i) {
      double part = 0.0;
      for (size_t c = 0; c < 3 && c < percent[i].size(); ++c)
        if (percent[i][c].is_number()) part = std::max(part, percent[i][c].get<double>());
      return part;
    };
    std::stable_sort(shown.begin(), shown.end(), [&](size_t a, size_t b) { return most(a) > most(b); });
    shown.resize(kModeRows);
    std::sort(shown.begin(), shown.end());
  }
  std::vector<kit::MetricRow> rows;
  for (const size_t i : shown)
    rows.push_back({"Mode " + std::to_string(i + 1), "", cells(percent[i], false)});
  const auto &sum = mass["sum_percent"];
  rows.push_back({"Together", "", cells(sum, true)});
  if (kit::cardBegin("moving_mass", "Mass that moves, in %", "study_modal")) {
    kit::metricTable("modes", {"X", "Y", "Z"}, rows, "Mode");
    std::string low;
    for (size_t c = 0; c < 3 && c < sum.size(); ++c)
      if (sum[c].is_number() && sum[c].get<double>() < 90.0) low += (low.empty() ? "" : ", ") + std::string(1, "XYZ"[c]);
    kit::dimText("When the supports shake along an axis, each mode moves this share of the part.");
    if (shown.size() < percent.size())
      kit::dimText(("These " + std::to_string(shown.size()) + " of " + std::to_string(percent.size()) +
                    " modes move the most. Together counts all of them.").c_str());
    if (!low.empty())
      kit::dimText(("Below 90 % along " + low + ". For launch or earthquake loads, set \"And until they move\" to 90 % in the setup.").c_str());
  }
  kit::cardEnd();
}

// What each held place takes. `heads`: a name and the engine's list of places, one table each.
// How far each number moves when the inputs are off as far as the user said (contracts/worker_rpc.md, "How far a result
// moves with its inputs").
void drawRanges(const Study &s, const SimManager::UnitSys &u) {
  const auto ranges = s.advResult.is_object() ? s.advResult.value("ranges", nlohmann::json()) : nlohmann::json();
  const auto results = sim::jarr(ranges, "results");
  if (results.empty())
    return;
  if (kit::cardBegin("ranges", "How far this can move", "results")) {
    if (const auto by = sim::jobj(ranges, "judged_by"); s.type == StudyType::Fatigue &&
        (by.value("theory", std::string()) != kTheoryKeys[s.fatigueMethod < 0 || s.fatigueMethod > 4 ? 0 : s.fatigueMethod] ||
         std::abs(by.value("reliability_factor", 1.0) - reliability_ke(s.fatigueReliability)) > 1e-6)) {
      kit::dimText("The mean-stress theory or the reliability was changed after this run. Run the study again to see how far its life can move.");
      kit::cardEnd();
      return;
    }
    const auto shown = [&](double v, const std::string &unit) {
      return unit == "s" ? vibration::timeText(v)
                         : kit::fmtValue(v * (unit == "MPa" ? u.stressFromMpa : unit == "mm" ? u.lenFromMm : 1.0), unit.empty() ? 3 : 4);
    };
    constexpr std::size_t kMost = 12;
    std::vector<kit::MetricRow> rows;
    std::vector<std::pair<std::string, std::string>> causes; // what moves which results the most
    for (const auto &one : results) {
      if (rows.size() == kMost) break;
      const std::string unit = one.value("unit", std::string());
      const auto ends = sim::jarr(one, "range");
      if (ends.size() != 2) continue;
      kit::MetricRow row;
      const std::string label = one.value("label", std::string());
      row.metric = label + (unit.empty() || unit == "s" ? "" : unit == "MPa" ? " (" + std::string(kit::unitText(u.stress)) + ")"
                            : unit == "mm" ? " (" + std::string(kit::unitText(u.len)) + ")" : " (" + unit + ")");
      const auto cell = [&](const nlohmann::json &v) {  // null: a life beyond the end of the S-N curve
        return v.is_number() ? shown(v.get<double>(), unit) : "Over " + kit::fmtValue(one.value("endless_above", 0.0) / 1e6, 3) + " million";
      };
      row.values = {{cell(one["value"])}, {cell(ends[0])}, {cell(ends[1])}};
      if (const std::string from = one.value("most_from", std::string()); !from.empty()) {
        auto at = std::find_if(causes.begin(), causes.end(), [&](const auto &c) { return c.first == from; });
        if (at == causes.end()) at = causes.insert(at, {from, {}});
        at->second += (at->second.empty() ? "" : "; ") + label;
      }
      rows.push_back(std::move(row));
    }
    kit::metricTable("ranges", {"As entered", "Lowest", "Highest"}, rows, "Range");
    if (causes.size() == 1) {
      kit::dimText(((rows.size() == 1 ? "It moves" : "All of them move") + std::string(" most with the ") + causes[0].first + ".").c_str());
    } else {
      for (const auto &[from, what] : causes) kit::dimText(("Moves most with the " + from + ": " + what + ".").c_str());
    }
    std::string entered;
    const auto scatter = ranges.value("scatter_percent", nlohmann::json::object());
    for (const auto &[name, percent] : scatter.items())
      entered += (entered.empty() ? "" : ", ") + name + " " + kit::fmtValue(percent.get<double>(), 3) + " %";
    for (const auto &one : sim::jarr(ranges, "dimensions"))
      entered += (entered.empty() ? "" : ", ") + one.value("name", std::string()) + " " + kit::fmtValue(one.value("tolerance", 0.0), 3) + " mm";
    kit::dimText(("With these off, up or down: " + entered + ".").c_str());
    for (const auto &one : results)
      if (const auto both = one.value("percent_together", nlohmann::json());
          both.is_object() && ranges["together"].value("worst_for", std::string()) == one.value("result", std::string()))
        kit::dimText(("Checked with all of them off at once, the way that is worst for it: " + one.value("label", std::string()) + " moves by " +
                      kit::fmtValue(both.value("solved", 0.0), 3) + " %. Adding up the single effects gives " +
                      kit::fmtValue(both.value("added", 0.0), 3) + " %.").c_str());
    if (results.size() > rows.size()) kit::dimText("The report lists the rest.");
    kit::dimText((std::string("The mesh error is in it. Not in it: other inputs, how far real ") +
                  (sim::jobj(ranges, "scatter_percent").contains("supports") ? "" : "supports and ") +
                  "joints give way, and what the study assumes.").c_str());
  }
  kit::cardEnd();
}

void drawSupports(const std::vector<std::pair<std::string, nlohmann::json>> &tables, bool us) {
  if (std::all_of(tables.begin(), tables.end(), [](const auto &t) { return !t.second.is_array() || t.second.empty(); })) return;
  if (kit::cardBegin("supports", "Forces at the fixtures", "fixture")) {
    const auto force = [&](double n) { return kit::fmtQuantity(us ? n * 0.224808943 : n, us ? "lbf" : "N"); };
    const auto moment = [&](double nmm) {
      return kit::fmtQuantity(nmm * (us ? 0.00885074579 : 1e-3), us ? "lbf\xc2\xb7in" : "N\xc2\xb7m");
    };
    for (const auto &[head, places] : tables) {
      if (!places.is_array() || places.empty()) continue;
      std::map<int, int> count, seen;
      for (const auto &p : places) ++count[p.value("fixture", 0)];
      std::vector<std::pair<double, kit::MetricRow>> rows;
      std::vector<std::string> tips;
      tips.reserve(places.size());
      for (const auto &p : places) {
        const int fixture = p.value("fixture", 0), place = ++seen[fixture];
        double most = 0.0, turns = 0.0;
        finiteNumber(p, "max_force_n", most);
        finiteNumber(p, "max_moment_nmm", turns);
        std::string tip;
        for (const auto &[key, name, text] : {std::tuple{"force_n", "Force", 0}, {"moment_nmm", "Moment", 1}}) {
          const auto v = p.value(key, nlohmann::json::array());
          tip += std::string(name) + " along X, Y and Z: ";
          for (size_t k = 0; k < v.size(); ++k)
            tip += (k ? ", " : "") + (v[k].is_number() ? (text ? moment(v[k].get<double>()) : force(v[k].get<double>())) : std::string("\xe2\x80\x94"));
          tip += ". ";
        }
        if (const auto at = p.value("at_mm", nlohmann::json()); at.is_array() && at.size() == 3) {
          char middle[96];
          std::snprintf(middle, sizeof middle, "About its middle at X %.4g  Y %.4g  Z %.4g mm.", at[0].get<double>(), at[1].get<double>(), at[2].get<double>());
          tip += middle;
        }
        tips.push_back(std::move(tip));
        kit::MetricRow row;
        row.metric = "Fixture " + std::to_string(fixture + 1) + (count[fixture] > 1 ? ", place " + std::to_string(place) : "");
        row.values = {{force(most)}, {moment(turns)}};
        row.tooltip = tips.back().c_str();
        rows.push_back({most, std::move(row)});
      }
      constexpr size_t kShown = 12;
      if (rows.size() > kShown)
        std::stable_sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
      std::vector<kit::MetricRow> shown;
      for (size_t i = 0; i < std::min(rows.size(), kShown); ++i) shown.push_back(rows[i].second);
      kit::metricTable(head.c_str(), {"Force", "Moment"}, shown, head.c_str());
      if (rows.size() > kShown)
        kit::dimText(("The " + std::to_string(kShown) + " that carry the most, of " + std::to_string(rows.size()) + ".").c_str());
    }
    kit::dimText("Size the bolts there with these. Hover a row for the directions.");
  }
  kit::cardEnd();
}
} // namespace

void simmgr::drawEngineWarnings(const nlohmann::json &warnings) {
  for (const auto &item : warnings) {
    if (!item.is_string())
      continue;
    kit::inlineStatus(loosenote::sentence(item.get<std::string>()).c_str(), kit::Tone::Warn);
  }
}

// What a flow solver says about its accuracy: the cautions, and with `all` the other notes too.
static void drawFlowNotes(const Study &s, bool all) {
  for (const auto &note : s.solverNotes) {
    if (std::find(s.warnings.begin(), s.warnings.end(), note) != s.warnings.end())
      continue; // already shown as a warning
    if (savedresult::caution(note))
      kit::inlineStatus(note.c_str(), kit::Tone::Warn);
    else if (all)
      kit::dimText(note.c_str());
  }
}

// Results step with no result. The pinned footer owns the actions (primary "Run <type>", plus
// the blocker and "Go to <step>" when setup blocks the run), so the body says only what will
// appear here — never the blocker again (one place per message).
void SimManager::drawResultsEmpty(AppState &st, Study &s) {
  (void)st;
  // This study is solving: the footer carries progress + Cancel; the body says so.
  const SimRunUi ru = runUi();
  if (ru.running && ru.studyId == s.id) {
    kit::spinner(ru.stage.empty() ? "Solving\xe2\x80\xa6" : ru.stage.c_str());
    return;
  }
  // Solved before the document was closed: the record kept the headline and its warnings.
  if ((!s.summary.empty() || !s.warnings.empty()) && !savedresult::noResult(s.summary)) {
    kit::inlineStatus(s.summary.empty() ? "This study was solved earlier."
                                        : ("Last run: " + s.summary).c_str(), kit::Tone::Neutral);
    if (savedresult::old(s.resultVersion))
      kit::inlineStatus(savedresult::kOldResult, kit::Tone::Warn);
    drawEngineWarnings(s.warnings);
    if (isFlowFamily(s.type))
      drawFlowNotes(s, true);
    kit::dimText("The plot is not saved with the document, and the part may have changed since. "
                 "Run the study again to see the full result.");
    return;
  }
  const char *body = runBlocker(s).empty() ? "Run the study to see results."
                                           : "Results appear here once the study runs.";
  kit::emptyState(studyTypeIcon(s.type), "No results yet", body);
}

bool SimManager::probingResult() const {
  return !probingStudyId_.empty() && resultShown_ && node_ == SimNode::Results &&
         probingStudyId_ == shownStudyId_ && sel_ >= 0 && sel_ < (int)studies_.size() &&
         studies_[sel_].id == probingStudyId_ && studies_[sel_].hasResult;
}

bool SimManager::resultSurfaceShown() const {
  return resultShown_ && !(sel_ >= 0 && sel_ < (int)studies_.size() &&
                           studies_[sel_].id == shownStudyId_ &&
                           studies_[sel_].type == StudyType::Motion);
}

void SimManager::drawResultExtreme(AppState &st, const simscene::ViewportCtx &vp, ImDrawList *dl) {
  extreme_.box = {};
  animation_.drawNote(st, vp, dl);
  if (animation_.active() || !resultShown_ || !extreme_.present || !st.renderer || !st.colormapOn || !st.legendOn) return;
  float p[3];
  for (int axis = 0; axis < 3; ++axis)
    p[axis] = extreme_.position[axis] + st.renderer->drawnDeformScale() * extreme_.displacement[axis];
  ImVec2 at;
  if (!simscene::worldToScreen(vp, p, at)) return;
  // An open ring, so the colour at the point itself stays visible, and the value well clear of it
  // on a leader: outwards from the middle of the view and up, or down where the view ends.
  const float line = ImGui::GetTextLineHeight(), r = line * 0.6f, pad = metrics::px(4);
  // On the far side of the part, or where the exaggerated movement draws another part over the point, the
  // ring stands on the colour of another place: say so.
  std::array<float, 17> view;
  std::copy(vp.cam.mvp.m, vp.cam.mvp.m + 16, view.begin());
  view[16] = st.renderer->drawnDeformScale();
  if (view != extreme_.view && !vp.navigating) {
    extreme_.view = view;
    float o[3], d[3], value = 0.0f, gap = 0.0f, apart = 0.0f;
    Vec3 front, shift;
    simscene::screenRay(vp, at, o, d);
    if (st.renderer->probeScalar(st.activeScalarField, {o[0], o[1], o[2]}, {d[0], d[1], d[2]}, front, shift, value)) {
      apart = std::hypot(front.x - extreme_.position[0], front.y - extreme_.position[1], front.z - extreme_.position[2]);
      front = front + shift * view[16];
      gap = (p[0] - front.x) * d[0] + (p[1] - front.y) * d[1] + (p[2] - front.z) * d[2];
    }
    const float reach = 4.0f * st.renderer->worldPerPixel(vp.vh);
    extreme_.hidden = gap > reach ? " (far side)" : gap > -reach && apart > reach ? " (hidden)" : "";
  }
  extreme_.at = {at.x, at.y};
  const std::string text = extreme_.text + extreme_.hidden;
  const ImVec2 size = ImGui::CalcTextSize(text.c_str());
  const ImVec2 box(size.x + pad * 2.0f, size.y + pad * 2.0f);
  ImVec2 lo = vp.imgMin, hi = vp.imgMax;
  ui::viewportClearRect(lo, hi);
  const float side = at.x < (lo.x + hi.x) * 0.5f ? -1.0f : 1.0f;
  const float up = at.y - line * 5.0f - box.y > lo.y ? -1.0f : 1.0f;
  const ImVec2 middle(
      std::max(lo.x + pad + box.x * 0.5f, std::min(hi.x - pad - box.x * 0.5f, at.x + side * line * 3.0f)),
      at.y + up * (line * 5.0f + box.y * 0.5f));
  // Never under the legend, wherever the user put it.
  LayoutBox place{middle.x - box.x * 0.5f, middle.y - box.y * 0.5f,
                  middle.x + box.x * 0.5f, middle.y + box.y * 0.5f};
  ImVec2 legend0, legend1;
  const float gap = metrics::px(6);
  place = placeClear(place, {lo.x + pad, lo.y + pad, hi.x - pad, hi.y - pad},
                     ui::legendRect(legend0, legend1)
                         ? LayoutBox{legend0.x - gap, legend0.y - gap, legend1.x + gap, legend1.y + gap}
                         : LayoutBox{},
                     {at.x - r, at.y - r, at.x + r, at.y + r});
  const ImVec2 box0(place.x0, place.y0), box1(place.x1, place.y1);
  extreme_.box = {std::min(box0.x, at.x - r), std::min(box0.y, at.y - r),
                  std::max(box1.x, at.x + r), std::max(box1.y, at.y + r)};
  const ImVec2 target((box0.x + box1.x) * 0.5f, (box0.y + box1.y) * 0.5f);
  const float dx = target.x - at.x, dy = target.y - at.y;
  const float length = std::max(1.0f, std::sqrt(dx * dx + dy * dy));
  const ImVec2 start(at.x + dx / length * r, at.y + dy / length * r);
  const ImU32 ink = Palette::toU32(palette.text), paper = Palette::toU32(palette.panelBg);
  dl->PushClipRect(vp.imgMin, vp.imgMax, true);
  dl->AddLine(start, target, paper, metrics::stroke(3.0f));
  dl->AddLine(start, target, ink, metrics::stroke(1.0f));
  dl->AddCircle(at, r, paper, 0, metrics::stroke(3.5f));
  dl->AddCircle(at, r, ink, 0, metrics::stroke(1.5f));
  dl->AddRectFilled(box0, box1, paper, metrics::px(3));
  dl->AddText({box0.x + pad, box0.y + pad}, ink, text.c_str());
  dl->PopClipRect();
}

bool SimManager::handleResultProbe(AppState &st, const simscene::ViewportCtx &vp, ImDrawList *dl) {
  if (!probingResult()) return false;
  if (!st.renderer || st.renderer->meshGeneration() != probeMeshGeneration_ ||
      !st.colormapOn || animation_.active() || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
    probingStudyId_.clear();
    probePressed_ = false;
    return false;
  }

  Study &study = studies_[sel_];
  if (vp.hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    probePressed_ = vp.hovered;
  if (vp.navigating || ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left))
    probePressed_ = false;
  const bool clicked = probePressed_ && vp.hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Left);
  if (clicked) {
    probePressed_ = false;
    float o[3], d[3], raw = 0;
    simscene::screenRay(vp, ImGui::GetMousePos(), o, d);
    Vec3 at, offset;
    if (st.renderer->probeScalar(st.activeScalarField, {o[0],o[1],o[2]}, {d[0],d[1],d[2]},
                                 at, offset, raw)) {
      Study::Probe sample;
      sample.field = st.activeScalarField;
      double multiplier = 1;
      fieldMeta(st, sample.field, sample.label, sample.unit, multiplier);
      if (study.type == StudyType::Topology) {
        sample.label = study.topoFieldLabel;
        sample.unit = study.topoFieldUnit;
        multiplier = study.topoFieldFromSI;
      }
      sample.value = raw * multiplier;
      sample.position = {at.x, at.y, at.z};
      sample.displacement = {offset.x, offset.y, offset.z};
      study.resultProbes.push_back(std::move(sample));
    } else {
      st.toast(ToastLevel::Info, "No value here. Click a colored result surface.");
    }
  }

  // Reproject the sample at the current deformation scale when the user orbits or zooms.
  dl->PushClipRect(vp.imgMin, vp.imgMax, true);
  for (size_t i = 0; i < study.resultProbes.size(); ++i) {
    const auto &sample = study.resultProbes[i];
    if (sample.field != st.activeScalarField) continue;
    auto movement = st.docMeshCircles ? st.renderer->movementNear(sample.position) : Renderer::Movement{};
    movement.now = sample.displacement;
    const auto shift = st.renderer->drawnShift(movement);
    float p[3];
    for (int axis = 0; axis < 3; ++axis) p[axis] = sample.position[axis] + shift[axis];
    ImVec2 screen;
    if (!simscene::worldToScreen(vp, p, screen)) continue;
    const float radius = ImGui::GetTextLineHeight() * 0.75f;
    const auto id = std::to_string(i + 1);
    const auto size = ImGui::CalcTextSize(id.c_str());
    const ImU32 ink = Palette::toU32(palette.text);
    const float r = std::max(radius, size.x * 0.5f + metrics::U(1));
    dl->AddCircleFilled(screen, r, Palette::toU32(palette.panelBg));
    dl->AddCircle(screen, r, ink, 0, metrics::stroke(1.25f));
    dl->AddText({screen.x - size.x * 0.5f, screen.y - size.y * 0.5f}, ink, id.c_str());
    if (vp.hovered && ImGui::IsMouseHoveringRect({screen.x-r, screen.y-r}, {screen.x+r, screen.y+r}))
      ImGui::SetTooltip("%s\n%.6g %s", sample.label.c_str(), sample.value, sample.unit.c_str());
  }
  dl->PopClipRect();
  return clicked;
}

namespace {
struct ResultCurve {
  std::string title, xLabel, yLabel;
  bool probes = false, continuous = false;
  std::vector<double> x, y;
  void append(double a, double b) {
    if (std::isfinite(a) && std::isfinite(b)) {
      x.push_back(a);
      y.push_back(b);
    }
  }
};

std::vector<ResultCurve> resultCurves(const Study &s, const SimManager::UnitSys &units) {
  std::vector<ResultCurve> plots;
  for (size_t i = 0; i < s.resultProbes.size(); ++i) {
    const auto &probe = s.resultProbes[i];
    const auto title = probe.label + (probe.unit.empty() ? "" : " (" + probe.unit + ")");
    auto series = std::find_if(plots.begin(), plots.end(),
                               [&](const ResultCurve &p) { return p.yLabel == title; });
    if (series == plots.end()) {
      plots.push_back({"Surface samples", "Probe number", title, true});
      series = plots.end() - 1;
    }
    series->append(i + 1, probe.value);
  }
  if (s.type == StudyType::Modal) {
    plots.push_back({"Modal frequencies", "Mode", "Frequency (Hz)"});
    for (size_t i = 0; i < s.freqs.size(); ++i) plots.back().append(i + 1, s.freqs[i]);
  }
  if (s.type == StudyType::Buckling && s.advResult.contains("modes") &&
      s.advResult["modes"].is_array()) {
    plots.push_back({"Buckling modes", "Mode", "Load factor"});
    int index = 0;
    for (const auto &mode : s.advResult["modes"]) {
      ++index;
      double factor = 0;
      if (finiteNumber(mode, "load_factor", factor)) plots.back().append(index, factor);
    }
  }
  if (s.type == StudyType::Static && s.adaptPasses.size() > 1) {
    plots.push_back({"Mesh convergence", "Refinement pass",
                     std::string("Peak stress (") + units.stress + ")"});
    for (const auto &pass : s.adaptPasses)
      plots.back().append(pass.pass, pass.maxVonMisesMpa * units.stressFromMpa);
  }
  const char *history = s.advResult.contains("plot_frames") ? "plot_frames" : "frames";
  if (s.type == StudyType::ThermalFea && s.advResult.contains(history) &&
      s.advResult[history].is_array()) {
    plots.push_back({"Thermal history", "Time (s)", "Peak temperature (\xc2\xb0" "C)", false, true});
    for (const auto &frame : s.advResult[history]) {
      double time = 0, peak = 0;
      if (finiteNumber(frame, "t_s", time) && finiteNumber(frame, "max_temp_c", peak))
        plots.back().append(time, peak);
    }
  }
  if (s.type == StudyType::FreqResponse && s.frSweep.size() == s.frAccel.size()) {
    plots.push_back({"Harmonic response", "Frequency (Hz)", "Acceleration (g)", false, true});
    for (size_t i = 0; i < s.frSweep.size(); ++i)
      plots.back().append(s.frSweep[i], s.frAccel[i]);
    int sensor = 0;
    for (const auto &reading : vibration::readings(s.advResult)) {
      if (reading.curve.empty() || reading.curve.size() != s.frSweep.size()) continue;
      plots.push_back({"Accelerometer " + std::to_string(++sensor), "Frequency (Hz)", "Acceleration (g)", false, true});
      for (size_t i = 0; i < s.frSweep.size(); ++i) plots.back().append(s.frSweep[i], reading.curve[i]);
    }
  }
  if (isFlowFamily(s.type) && !s.dragTrace.empty()) {
    plots.push_back({"Drag history", "Solver sample", "Drag (N)"});
    for (size_t i = 0; i < s.dragTrace.size(); ++i)
      plots.back().append(1 + i * s.dragTraceStride, s.dragTrace[i]);
  }
  plots.erase(std::remove_if(plots.begin(), plots.end(),
                             [](const ResultCurve &p) { return p.x.empty(); }), plots.end());
  return plots;
}
} // namespace

void SimManager::drawResultAnalysis(AppState &st, Study &s) {
  animation_.drawCard(st, s);
  const bool surface = resultShown_ && shownStudyId_ == s.id && !s.overlayPath.empty() &&
                       st.docMeshHasScalar && st.renderer && st.colormapOn &&
                       st.renderer->meshGeneration() == probeMeshGeneration_;
  const bool armed = probingResult();
  const bool together = surface && ImGui::GetContentRegionAvail().x >
      ImGui::CalcTextSize("Probe surface").x + ImGui::CalcTextSize("Export report...").x +
      kit::padX() * 5 + ImGui::GetStyle().ItemSpacing.x;
  if (surface) {
    if (kit::secondaryButton(armed ? "Stop probing###probe" : "Probe surface###probe")) {
      probingStudyId_ = armed ? "" : s.id;
      animation_.stop(); // a probe reads the solved result
      probePressed_ = false;
    }
    kit::itemTooltip("Click the colored surface to sample the viewport field. "
                     "Values are interpolated from the displayed mesh.");
    if (together) ImGui::SameLine();
  }
  const bool exportReport = kit::secondaryButton("Export report...###export_study_report");
  if (isStaticFamily(s.type) || vibrates(s.type) || s.type == StudyType::Buckling || s.type == StudyType::Fatigue)
    kit::checkbox("review_record", "With a review record to fill in", &reviewRecord_,
                  "Adds the fields that a design review or NASA-STD-7009B asks for: intended use, sources of the inputs, "
                  "reviews and accepted risks.");
  if (armed)
    kit::dimText("Click points on the colored surface. Two samples of a field create a graph. Esc stops probing.");

  if (!s.resultProbes.empty()) {
    if (disclosureCardBegin("samples", "Surface probes", "results", true)) {
      kit::dimText("Interpolated values at undeformed coordinates (mm).");
      for (size_t i = 0; i < s.resultProbes.size(); ++i) {
        const auto &p = s.resultProbes[i];
        const auto id = std::to_string(i + 1);
        kit::keyValueRowId(id.c_str(), (id + ". " + p.label).c_str(),
                           kit::fmtQuantity(p.value, p.unit.c_str(), 5).c_str());
        ImGui::TextWrapped("X %.5g   Y %.5g   Z %.5g", p.position[0], p.position[1], p.position[2]);
      }
      if (kit::secondaryButton("Undo last probe")) s.resultProbes.pop_back();
      if (!s.resultProbes.empty() && kit::secondaryButton("Clear probes")) s.resultProbes.clear();
    }
    kit::cardEnd();
  }

  const auto curves = resultCurves(s, unitSys(st));
  bool copy = false;
  if (!curves.empty()) {
    for (size_t i = 0; i < curves.size(); ++i) {
      const auto &curve = curves[i];
      if (curve.y.size() < 2) continue;
      ImGui::PushID((int)i);
      if (disclosureCardBegin("curve", curve.title.c_str(), "results", true)) {
        kit::PlotSpec p;
        p.x = curve.x;
        p.xAxis.title = curve.xLabel.c_str();
        p.xAxis.integer = !curve.continuous;
        p.yAxis.title = curve.yLabel.c_str();
        p.series.push_back({curve.yLabel.c_str(), curve.y});
        if (s.type == StudyType::FreqResponse && curve.continuous && curve.x.front() > 0.0 && curve.x.back() > curve.x.front()) {
          // Resonances stand apart on log paper, where a vibration response is read.
          p.xAxis.log = p.yAxis.log = true;
          p.xAxis.min = curve.x.front();
          p.xAxis.max = curve.x.back();
        }
        p.series.back().line = curve.xLabel != "Mode";  // nothing lies between two modes
        p.series.back().points = curve.x.size() < 100 || !p.series.back().line;
        kit::linePlot("result_curve", p);
      }
      kit::cardEnd();
      ImGui::PopID();
    }
    copy = kit::secondaryButton("Copy data as CSV");
  }

  if (!copy && !exportReport) return;
  auto probes = nlohmann::json::array(), plots = nlohmann::json::array();
  std::string csv = "series,x_label,x,y_label,y,x_mm,y_mm,z_mm\n";
  auto quoted = [](const std::string &s) {
    std::string out = "\"";
    for (char c : s) {
      if (c == '"') out += '"';
      out += c;
    }
    return out + '"';
  };
  for (size_t i = 0; i < s.resultProbes.size(); ++i) {
    const auto &p = s.resultProbes[i];
    probes.push_back({{"Probe", i+1}, {"Field", p.label}, {"Value", p.value}, {"Unit", p.unit},
                      {"X (mm)", p.position[0]}, {"Y (mm)", p.position[1]}, {"Z (mm)", p.position[2]}});
  }
  for (const auto &curve : curves) {
    if (curve.probes && curve.y.size() >= 2)
      plots.push_back({{"title", curve.title}, {"x_label", curve.xLabel}, {"y_label", curve.yLabel},
                       {"x", curve.x}, {"y", curve.y}});
    if (!copy) continue;
    for (size_t i = 0; i < curve.y.size(); ++i) {
      csv += quoted(curve.title) + "," + quoted(curve.xLabel) + "," +
             nlohmann::json(curve.x[i]).dump() + "," + quoted(curve.yLabel) + "," +
             nlohmann::json(curve.y[i]).dump();
      if (curve.probes) {
        const auto &p = s.resultProbes[(size_t)curve.x[i] - 1];
        for (float coordinate : p.position) csv += "," + nlohmann::json(coordinate).dump();
      } else csv += ",,,";
      csv += "\n";
    }
  }
  if (copy) {
    ImGui::SetClipboardText(csv.c_str());
    st.toast(ToastLevel::Info, "Copied result data as CSV.");
  }
  if (exportReport) exportStudyReport(st, s, std::move(probes), std::move(plots));
}

void SimManager::drawResultControls(AppState &st, Study &s) {
  if (s.type == StudyType::Topology) {
    if (s.hasResult) drawResultAnalysis(st, s);
    drawTopologyResults(st, s);
    return;
  }
  // Multiphysics kinds render numeric/plot results (no viewport overlay).
  if (s.type == StudyType::Buckling || s.type == StudyType::FreqResponse ||
      s.type == StudyType::ThermalFea) {
    drawAdvancedResults(st, s);
    return;
  }
  // Motion results: timeline + trace plot — no colormap, no metric table.
  if (s.type == StudyType::Motion) {
    if (s.motionHasResult) drawResultAnalysis(st, s);
    drawMotionResults(st, s);
    return;
  }

  if (!s.hasResult) {
    drawResultsEmpty(st, s);
    return;
  }
  // drawForm owns the single scrolling body; results stay in it so the pinned
  // footer action remains outside the scroll region.
  const UnitSys u = unitSys(st);
  const char *stressU = kit::unitText(u.stress);
  const char *lenU = kit::unitText(u.len);
  const char *degC = kit::unitText(kit::Unit::DegC);
  const bool flow = isFlowFamily(s.type);
  const bool thermalFlow =
      flow && (s.type == StudyType::Thermal || s.flowThermal) &&
      flowFieldPresent(s.flowFields, "temperature");
  const bool indicative =
      flow && savedresult::indicative(s.dragError, s.warnings, s.solverNotes);
  const nlohmann::json &sm = s.resultSummary;
  auto num = [&](const char *key, double def) {
    double v = def;
    return (sm.is_object() && finiteNumber(sm, key, v)) ? v : def;
  };

  // ---- static: headline factor of safety per the selected failure criterion
  // (fall back to von Mises if the engine build lacks the criterion keys).
  const bool isStatic = isStaticFamily(s.type);
  const char *fosKey =
      (s.criterion == FailureCriterion::Tresca)      ? "min_fos_tresca"
      : (s.criterion == FailureCriterion::MaxNormal) ? "min_fos_rankine"
                                                     : "min_fos";
  const char *critName =
      (s.criterion == FailureCriterion::Tresca)      ? "Tresca"
      : (s.criterion == FailureCriterion::MaxNormal) ? "max normal"
                                                     : "von Mises";
  const double fos = isStatic ? num(fosKey, num("min_fos", 0.0)) : 0.0;
  const double yielded = isStatic ? yieldedShare(s) : 0.0;
  const bool fosFail = isStatic && !(yielded > 0.0) && fos > 0.0 && fos < 1.0;
  // von Mises FoS < 1 <=> the peak von Mises stress exceeds the material yield.
  const bool vmExceeds = isStatic && num("min_fos", 99.0) < 1.0;
  // A headline value that is not the part's own stays, marked, with the value elsewhere.
  const char *shownFos = sm.contains(fosKey) ? fosKey : "min_fos";
  const bool fosLoose = isStatic && loosenote::affected(sm, shownFos);
  const auto fosRest = loosenote::elsewhere(sm, shownFos);
  const bool fosOpen = isStatic && !loosenote::settled(sm, shownFos);
  const loosenote::Words fosWords = loosenote::words(sm, shownFos);
  const bool adaptShort =
      isStatic && !s.adaptPasses.empty() && !s.adaptEtaTargetMet;
  // Linear elements: the engine sends no safety factor and says why.
  const std::string draft = draftNote(s);
  const double vmMpa = isStatic ? num("max_von_mises_mpa", 0.0) : 0.0;
  // The solver caps every factor of safety at 15 (fea_run clamp_fos); a value
  // at the cap means "15 or more", never a computed 15.
  constexpr double kFosCap = 15.0;
  const bool fosAtCap = fos >= kFosCap - 1e-6;
  const std::string fosTip =
      std::string("Minimum factor of safety (") + critName + " criterion)." +
      (fosAtCap ? " The solver reports factors of safety up to 15; this part "
                  "is at least that safe everywhere."
                : "");
  // Same masking as the peak chip: the ring of elements around ideal fixtures
  // is left out of the headline numbers (clamp singularity). When the full
  // nodal peak there is clearly higher, show it separately with the reason.
  const double vmRawMpa = isStatic ? num("max_von_mises_raw_mpa", 0.0) : 0.0;
  const bool peakMasked = vmRawMpa > vmMpa * 1.05;
  const auto reduction = sm.find("max_von_mises_reduction");
  const bool atWelds = reduction != sm.end() && reduction->is_string() &&
                       reduction->get<std::string>().find("weld") != std::string::npos;
  // Flow context for the verdict line: the inputs that frame the numbers
  // (speed, Reynolds), which the chips and the metric card do not repeat.
  std::string flowContext;
  if (flow) {
    flowContext = "Steady flow at " +
                  kit::fmtQuantity(s.flowSpeed, kit::unitText(kit::Unit::m_s));
    if (s.reynolds > 0.0)
      flowContext += ", Reynolds ~" + kit::fmtValue(s.reynolds, 3);
    flowContext += ".";
  }

  // ---- 1. headline outcome: each number appears ONCE — in a chip here, or as
  // a row of the key-metrics card below, never both. The verdict line carries
  // words (holds / yields, flow context), not the chip values again.
  {
    kit::Status status = kit::Status::Done;
    std::vector<OutcomeChip> chips;
    std::string verdict;
    std::string fatigueTip, collapseTip;
    if (isStatic) {
      const bool fails = fosLoose ? fosRest && *fosRest < 1.0 : fosFail;
      status = fails ? kit::Status::Failed
               : adaptShort || fosOpen || !draft.empty() ? kit::Status::Retry
                                                         : kit::Status::Done;
      if (!draft.empty()) {
        chips.push_back({"Coarse mesh", "", kit::Tone::Warn});
        verdict = "No safety factor from this mesh.";  // the warning below says why
      } else if (yielded > 0.0) {
        status = kit::Status::Retry;
        chips.push_back({"Yields", kit::fmtValue(100.0 * yielded, 3) + " % of the part", kit::Tone::Warn,
                         "Stress in yielded metal hardly rises any more, so a factor of safety would say "
                         "nothing about how close the part is to collapse."});
        if (double stays = 0.0; finiteNumber(s.advResult["plasticity"], "permanent_disp_mm", stays)) {
          const bool sure = s.advResult["plasticity"].value("unloads_elastically", true);
          chips.push_back({"Stays deformed", (sure ? "" : "about ") + kit::fmtQuantity(stays * u.lenFromMm, lenU, 3),
                           kit::Tone::Warn,
                           sure ? "The largest movement that is left once the load is gone."
                                : "The largest movement that is left once the load is gone. An estimate: the "
                                  "metal yields again as the load comes off."});
        }
        verdict = "Carries this load, but part of it yields.";
      } else if (fos > 0.0) {
        chips.push_back({fosLoose ? std::string("Min FoS, ") + fosWords.where : "Min FoS",
                         fosAtCap ? std::string("15 or more") : kit::fmtValue(fos, 3),
                         fosOpen ? kit::Tone::Warn : fosLoose ? kit::Tone::Neutral
                         : fosFail ? kit::Tone::Err : kit::Tone::Ok,
                         fosTip.c_str()});
        if (fosLoose && fosRest)
          chips.push_back({"Min FoS elsewhere",
                           *fosRest >= kFosCap - 1e-6 ? std::string("15 or more")
                                                      : kit::fmtValue(*fosRest, 3),
                           fails ? kit::Tone::Err : kit::Tone::Ok, fosWords.why});
        verdict = std::string(fails ? "Yields under this load (" : "Holds under this load (") +
                  critName + " criterion" +
                  (fosLoose ? std::string(", leaving out ") + fosWords.without + ")." : ").");
        const double decides = fosLoose ? fosRest.value_or(0.0) : fos;
        if (double off = 0.0; finiteNumber(sm, "peak_stress_mesh_error_percent", off) && decides >= 1.0 &&
                              decides < 1.0 + off / 100.0) {
          status = kit::Status::Retry;
          verdict = "Holds by less than the mesh error, so it may yield.";
        }
        if (fosLoose && !fosRest)
          verdict = std::string("No verdict: no part of the mesh is away from ") + fosWords.without + ".";
      }
      // A honeycomb core, a ply or a thin facing that can wrinkle is judged by itself. min_fos knows nothing of it.
      double along = 0.0, alongRaw = 99.0;
      const bool layered = sm.contains("directional_fos"), haveAlong = finiteNumber(sm, "directional_fos", along);
      finiteNumber(sm, "directional_fos_raw", alongRaw);
      const bool onlyLayers = layered && fos <= 0.0 && jointVerdict(s, "directional") != "not_valid";
      if (const std::string noFos = loosenote::noSafetyFactor(sm); !noFos.empty() && !onlyLayers) {
        status = kit::Status::Failed;
        chips.push_back({"Min FoS", "Not valid", kit::Tone::Err,
                         "The note below says why. Solve again with that corrected."});
        verdict = noFos + ". No verdict can be given.";
      } else if (layered) {
        const bool beside = alongRaw < 1.0;  // over its strength next to a held face
        const char *name = onlyLayers ? "Min FoS" : "Min FoS, layers";
        const std::string by = s.advResult.is_object() && s.advResult.contains("directional") ? s.advResult["directional"].value("governed_by", std::string()) : std::string();
        const bool wrinkles = by.size() > 9 && by.compare(by.size() - 9, 9, "wrinkling") == 0;
        chips.push_back({name, !haveAlong ? std::string("Not judged") : along >= kFosCap - 1e-6 ? std::string("15 or more") : kit::fmtValue(along, 3),
                         !haveAlong || (beside && along >= 1.0) ? kit::Tone::Warn : along < 1.0 ? kit::Tone::Err : kit::Tone::Ok,
                         haveAlong ? wrinkles ? "The compression at which a thin facing on its soft core may wrinkle, by a safe design rule, against the highest one."
                                              : "The strength that was given for each direction of the material against the highest stress along it."
                                   : "Give the strength of the material in its directions, under Material."});
        if (haveAlong && along < 1.0) {
          verdict = status == kit::Status::Failed ? wrinkles ? "Yields under this load, and a thin facing can wrinkle." : "Yields under this load, and the core or ply breaks."
                    : wrinkles                             ? "A thin facing can wrinkle under this load."
                                                           : "The core or ply breaks under this load.";
          status = kit::Status::Failed;
        } else if (status != kit::Status::Failed && (!haveAlong || beside)) {
          status = kit::Status::Retry;
          verdict = !haveAlong ? (onlyLayers ? "No verdict: the material has no strengths." : "The rest holds, but the core or ply could not be judged.")
                               : "Holds away from the held faces. Beside one a layer is over its strength.";
        } else if (onlyLayers) {
          verdict = "Holds under this load, along each direction of the material.";
        }
      }
      if (double times = 0.0; draft.empty() && s.advResult.is_object() && s.advResult.contains("plasticity") &&
                              finiteNumber(s.advResult["plasticity"], "collapse_factor", times)) {
        double off = 0.0;
        finiteNumber(s.advResult["plasticity"], "collapse_mesh_error_percent", off);
        const bool close = times < 1.0 + off / 100.0;
        if (close) {
          status = kit::Status::Retry;
          verdict = "Carries this load by less than the mesh error, so it may collapse.";
        }
        collapseTip = "Once every load is this many times as large, the yielded metal reaches across the part and it "
                      "gives way. " +
                      (off > 0.0 ? "The mesh can read this up to " + kit::fmtValue(off, 2) + " % high. " : std::string()) +
                      "The part can buckle before that, which this study does not see.";
        chips.push_back({"Collapses at", kit::fmtValue(times, 3) + " times this load",
                         close ? kit::Tone::Warn : kit::Tone::Neutral, collapseTip.c_str()});
      }
      const bool peakLoose = loosenote::affected(sm, "max_von_mises_mpa");
      const loosenote::Words peakWords = loosenote::words(sm, "max_von_mises_mpa");
      chips.push_back({peakLoose ? std::string("Peak stress, ") + peakWords.where : "Peak stress",
                       kit::fmtQuantity(vmMpa * u.stressFromMpa, stressU),
                       peakLoose ? (loosenote::settled(sm, "max_von_mises_mpa") ? kit::Tone::Neutral : kit::Tone::Warn)
                       : vmExceeds ? kit::Tone::Warn : kit::Tone::Neutral,
                       peakMasked && atWelds
                           ? "Highest von Mises stress. Beside fixed faces it is read from the stress just "
                             "outside them, and the strip under each weld bead is left out, because the stress "
                             "there depends on the mesh. Welds have their own check below. The color legend and "
                             "'Peak incl. weld lines' include those nodes, so they read higher."
                       : peakMasked
                           ? "Highest von Mises stress. At fixed faces it is read "
                             "from the stress just outside them: an ideal clamp "
                             "makes the stress beside it depend on the mesh. The "
                             "color legend and 'Peak incl. fixtures' include those "
                             "nodes, so they read higher."
                       : vmMpa > vmRawMpa * 1.01 && vmRawMpa > 0.0
                           ? "Highest von Mises stress, at a fixed face. It is read from the stress just outside. "
                             "The elements are too large to show it, so the colors end lower. Smaller elements show more of it."
                           : "Highest von Mises stress in the part."});
      if (peakLoose)
        if (const auto rest = loosenote::elsewhere(sm, "max_von_mises_mpa"))
          chips.push_back({"Peak elsewhere", kit::fmtQuantity(*rest * u.stressFromMpa, stressU),
                           kit::Tone::Neutral, peakWords.why});
      if (double off = 0.0; finiteNumber(sm, "peak_stress_mesh_error_percent", off))
        chips.push_back({"Mesh error", off < 1.0 ? std::string("under 1 %") : "about " + kit::fmtValue(off, 2) + " %",
                         off > 10.0 ? kit::Tone::Warn : kit::Tone::Neutral,
                         "How far the mesh can throw the peak stress off, up or down, and with it the factor of "
                         "safety. An estimate from how much the stress differs between neighboring elements; "
                         "smaller elements lower it."});
      // Parts that begin or stop touching, or bolts that lose pull, can stress the part more on the way.
      if (const auto before = sm.find("higher_before"); before != sm.end() && before->is_object()) {
        const double load = before->value("load", 0.0);
        double stress = 0.0, factor = 0.0;
        finiteNumber(*before, "max_von_mises_mpa", stress);
        const bool rated = finiteNumber(*before, "min_fos", factor);
        chips.push_back({load > 0.0 ? "At " + kit::fmtValue(100.0 * load, 2) + "% of the load" : std::string("Bolts tight, no load"),
                         kit::fmtQuantity(stress * u.stressFromMpa, stressU) + (rated ? ", FoS " + kit::fmtValue(factor, 3) : ""),
                         rated && factor < 1.0 ? kit::Tone::Err : kit::Tone::Warn,
                         "The part is stressed most here, before the full load. The other values and the picture "
                         "show the full load."});
        if (rated && factor < 1.0 && status != kit::Status::Failed) {
          status = kit::Status::Failed;
          verdict = "Yields before the full load is reached.";
        }
      }
      if (!s.adaptPasses.empty())
        chips.push_back({adaptShort ? "Under-resolved" : "Global target met", "",
                         adaptShort ? kit::Tone::Warn : kit::Tone::Neutral,
                         "The error indicator measures the mesh as a whole."});
      for (const bool bolts : {true, false}) {
        const std::string joint = jointVerdict(s, bolts ? "bolts" : "welds");
        if (joint.empty())
          continue;
        const bool fails = joint == "fail", marginal = joint == "marginal";
        const bool noted = !sim::jarr(s.advResult[bolts ? "bolts" : "welds"], "warnings").empty();
        chips.push_back({bolts ? "Bolts" : "Welds",
                         fails ? "Fail" : !marginal ? "Hold" : noted ? "See notes" : "Little margin",
                         fails ? kit::Tone::Err : marginal ? kit::Tone::Warn : kit::Tone::Ok,
                         bolts ? "The bolts, the clamp they keep on the parts, and slipping."
                               : "The welds and the heat-weakened metal beside them."});
        if (fails) {
          if (status != kit::Status::Failed)
            verdict = bolts ? "The parts hold, but the bolted joint does not."
                            : "The parts hold, but the welded joint does not.";
          status = kit::Status::Failed;
        } else if (marginal && status == kit::Status::Done) {
          status = kit::Status::Retry;
        }
      }
    } else if (s.type == StudyType::Modal) {
      if (s.freqs.empty()) {
        status = kit::Status::Retry;
        verdict = "The solver reported no natural frequencies.";
      } else {
        chips.push_back({"Modes", std::to_string(s.freqs.size())});
        // Motions of the whole part, which nothing or only rollers hold, come first at 0 Hz.
        const size_t first = (size_t)wholeMotions(s);
        if (first > 0)
          chips.push_back({"Moves as a whole", first == 1 ? "in 1 way" : "in " + std::to_string(first) + " ways", kit::Tone::Neutral,
                           "The supports let the part slide or turn without bending. These modes come first, at 0 Hz."});
        if (first < s.freqs.size())
          chips.push_back({first > 0 ? "First vibration" : "First mode", kit::fmtQuantity(s.freqs[first], "Hz")});
        else
          verdict = "All of these modes move the part as a whole. Solve more modes to see how it vibrates.";
        if (const int shown = shapeModeOf(st.activeScalarField); shown > 0 && shown != firstShape(s) && shown <= (int)s.freqs.size())
          chips.push_back({"Shown: mode " + std::to_string(shown),
                           kit::fmtQuantity(s.freqs[shown - 1], "Hz")});
      }
    } else if (s.type == StudyType::Fatigue && sm.is_object() &&
               sm.contains("theories") && sm["theories"].is_object()) {
      // Headline theory's safety factor and life at the design reliability
      // (the same evaluation as the per-theory table below).
      const int m =
          (s.fatigueMethod < 0 || s.fatigueMethod > 4) ? 0 : s.fatigueMethod;
      const double SeD =
          reliability_ke(s.fatigueReliability) * num("se_corrected_mpa", 0.0);
      const double Sut = num("sut_mpa", 0.0);
      const std::string noLife = loosenote::noSafetyFactor(sm);
      if (!noLife.empty()) {
        status = kit::Status::Failed;
        chips.push_back({"Fatigue FoS and life", "Not valid", kit::Tone::Err,
                         "The note below says why. Solve again with that corrected."});
        verdict = noLife + ". No life can be given.";
      }
      double saeq = 0.0;
      const auto &th = sm["theories"];
      if (th.contains(kTheoryKeys[m]) && th[kTheoryKeys[m]].is_object())
        finiteNumber(th[kTheoryKeys[m]], "sa_eq_mpa", saeq);
      if (noLife.empty() && SeD > 0.0 && Sut > 0.0) {
        const double ffos = saeq > 1e-9 ? SeD / saeq : 15.0;
        const double life = sn_life(saeq, SeD, Sut);
        const bool infinite = life >= 1e6;
        const bool lifeLoose = loosenote::affected(sm, "crit_sigma_a");
        const loosenote::Words lifeWords = loosenote::words(sm, "crit_sigma_a");
        const double saRest = loosenote::fatigueElsewhere(sm, kTheoryKeys[m]).value_or(saeq);
        const double fosRestLife = saRest > 1e-9 ? SeD / saRest : 15.0;
        const double lifeRest = sn_life(saRest, SeD, Sut);
        const auto yieldFos = loosenote::yieldFos(sm);
        const bool yields = yieldFos && *yieldFos < 1.0;
        const auto lifeText = [](double cycles) {
          return cycles >= 1e6 ? std::string("Infinite") : kit::fmtValue(cycles, 3) + " cycles";
        };
        status = yields || (lifeLoose ? fosRestLife : ffos) < 1.0 ? kit::Status::Failed
                 : lifeLoose ? kit::Status::Retry : kit::Status::Done;
        fatigueTip = std::string("Fatigue factor of safety (") +
                     kTheoryNames[m] + " mean-stress theory).";
        // With welds these are the metal's, and the welds have their own.
        const bool ofMetal = s.advResult.is_object() && s.advResult.contains("welds");
        chips.push_back({lifeLoose ? std::string("Fatigue FoS, ") + lifeWords.where : ofMetal ? "Metal fatigue FoS" : "Fatigue FoS",
                         saeq > 1e-9 ? kit::fmtValue(ffos, 3) : std::string("15 or more"),
                         lifeLoose ? kit::Tone::Warn : ffos < 1.0 ? kit::Tone::Err : kit::Tone::Ok,
                         fatigueTip.c_str()});
        if (lifeLoose)
          chips.push_back({"Fatigue FoS elsewhere", kit::fmtValue(fosRestLife, 3),
                           fosRestLife < 1.0 ? kit::Tone::Err : kit::Tone::Ok, lifeWords.why});
        if (yieldFos)
          chips.push_back({lifeLoose ? "Yield FoS elsewhere" : "Yield FoS",
                           *yieldFos >= 15.0 ? std::string("15 or more") : kit::fmtValue(*yieldFos, 3),
                           yields ? kit::Tone::Err : kit::Tone::Ok,
                           "Yield strength over the highest stress of the cycle. Below 1 the part "
                           "yields the first time the full load is applied."});
        if (yields) {
          chips.push_back({"Life", "Not valid", kit::Tone::Err,
                           "A fatigue life holds only for a part that stays elastic."});
        } else {
          if (lifeLoose)
            chips.push_back({"Life elsewhere", lifeText(lifeRest), kit::Tone::Neutral, lifeWords.why});
          chips.push_back({lifeLoose ? std::string("Life, ") + lifeWords.where : ofMetal ? "Metal life" : "Life", lifeText(life),
                           lifeLoose ? kit::Tone::Warn
                                     : infinite ? kit::Tone::Ok : kit::Tone::Neutral,
                           infinite ? "Runout: the alternating stress is below the "
                                      "endurance limit."
                                    : "Cycles to failure from the S-N curve."});
        }
        // A small error of the stress is a large one of the life.
        bool infiniteByLess = false;
        if (double off = 0.0; !yields && finiteNumber(sm, "peak_stress_mesh_error_percent", off) && off >= 1.0) {
          const double lifeWorse = sn_life(saRest * (1.0 + off / 100.0), SeD, Sut);
          infiniteByLess = lifeRest >= 1e6 && lifeWorse < 1e6;
          if (lifeRest < 1e6 || infiniteByLess)
            chips.push_back({"Life with " + kit::fmtValue(off, 2) + " % more stress", lifeText(lifeWorse),
                             infiniteByLess ? kit::Tone::Warn : kit::Tone::Neutral,
                             "The mesh can throw the stress off by about this much, up or down. Smaller elements lower it."});
        }
        // A weld cracks at a fraction of the stress that the plain metal takes.
        const auto welds = s.advResult.is_object() ? s.advResult.find("welds") : s.advResult.end();
        double weldLife = 0.0, weldFos = 0.0;
        const bool welded = !yields && welds != s.advResult.end() && welds->is_object();
        const bool weldKnown = welded && finiteNumber(*welds, "cycles", weldLife) &&
                               finiteNumber(*welds, "endurance_factor", weldFos);
        if (weldKnown)
          chips.push_back({"Weld life", weldFos >= 1.0 ? std::string("Over 10 million cycles") : kit::fmtValue(weldLife, 2) + " cycles",
                           weldFos >= 1.0 ? kit::Tone::Ok : kit::Tone::Warn,
                           "The first weld to crack, by the rules for welds (IIW-1823-07). About 98 of 100 such welds "
                           "last longer."});
        else if (welded)
          chips.push_back({"Weld life", "Not known", kit::Tone::Warn, "No life can be given for these welds. The note below says why."});
        // Parts that begin or stop touching can stress the worst point most between the ends of the cycle.
        const auto loads = sm.find("cycle_loads"), worst = sm.find("crit_loads");
        if (loads != sm.end() && worst != sm.end() && !loads->empty())
          for (const auto &at : *worst)
            if (at != loads->front() && at != loads->back() && at != 0.0)
              chips.push_back({"Worst at", kit::fmtValue(100.0 * at.get<double>(), 2) + "% of the load",
                               kit::Tone::Neutral,
                               "Parts begin or stop touching at this load, and the stress at the worst point turns "
                               "there. The life counts with it."});
        verdict = std::string((lifeLoose ? lifeRest >= 1e6 : infinite) ? "Infinite life"
                                                                       : "Finite life") +
                  (lifeLoose ? std::string(", leaving out ") + lifeWords.without + "," : "") + " at " + kit::fmtQuantity(s.fatigueReliability, "%") +
                  " reliability (" + kTheoryNames[m] + ").";
        if (infiniteByLess) {
          status = kit::Status::Retry;
          verdict = "Infinite life by less than the mesh error, so the part may crack in time.";
        }
        const std::string lifeAt = lifeLoose && lifeRest >= 1e6 ? loosenote::blockName(sm, "crit_sigma_a") : "";
        if (lifeAt == "inner_corner")
          verdict = "No verdict: a changing load cracks the part at the sharp inner corner first. Give "
                    "the corner its real radius and run again.";
        if (lifeAt == "contact_edges")
          verdict = "No verdict: a changing load can wear and crack the part where it presses on a sharp "
                    "edge. Round that edge and run again.";
        // The weld comes first when the metal would last longer. Without a life for it there is no verdict.
        if (weldKnown && weldFos < 1.0 && (infinite || weldLife < life)) {
          status = lifeLoose ? kit::Status::Retry : kit::Status::Failed;
          verdict = sim::jstr(*welds, "headline");
        } else if (welded && !weldKnown) {
          status = kit::Status::Retry;
          verdict = "The metal has a life, but the welds could not be judged, and they crack first.";
        }
        if (yields)
          verdict = "The part yields the first time the full load is applied, so it has no fatigue "
                    "life. Lower the stress or use a stronger material.";
      }
    } else if (thermalFlow) {
      status = indicative ? kit::Status::Retry : kit::Status::Done;
      chips.push_back({"Max temp", kit::fmtQuantity(s.cpMax, degC)});
      chips.push_back({"Inlet", kit::fmtQuantity(s.flowInletTempC, degC)});
      verdict = flowContext;
    } else if (flow) {
      status = indicative ? kit::Status::Retry : kit::Status::Done;
      chips.push_back({"Drag", kit::fmtQuantity(s.dragN, "N")});
      chips.push_back({"Cd", kit::fmtValue(s.cd, 3), kit::Tone::Neutral,
                       "Drag coefficient."});
      chips.push_back({"L/D", withError(s.ld, s.ldError), kit::Tone::Neutral,
                       s.ldError < 0.0 ? "Lift-to-drag ratio. Its error is not known."
                                       : "Lift-to-drag ratio, with this run's own error."});
      verdict = flowContext;
    }
    if (indicative)
      chips.push_back({"Qualitative", "", kit::Tone::Warn,
                       "Indicative result: see the note below."});
    addElementsChip(chips, s);
    drawOutcomeCard(status, chips, verdict);
  }

  // ---- 2. warnings, inline under the headline (a yielding part is already
  // the verdict + red chip; only a von Mises exceedance under another
  // criterion needs its own line)
  if (vmExceeds && !fosFail && !(yielded > 0.0) && !loosenote::affected(sm, "min_fos"))
    kit::inlineStatus("Peak von Mises stress exceeds the material yield "
                      "strength.",
                      kit::Tone::Warn);
  if (adaptShort)
    kit::inlineStatus("Adaptive refinement missed the global target. Treat the "
                      "stresses as under-resolved.",
                      kit::Tone::Warn);
  else if (isStatic && draft.empty() && !s.adaptPasses.empty())
    kit::inlineStatus("The global indicator can miss local stress peaks. "
                      "Compare peak stress on finer meshes before relying on "
                      "the safety factor.",
                      kit::Tone::Neutral);
  drawEngineWarnings(s.warnings);
  if (flow)
    drawFlowNotes(s, false);
  if (!s.banner.empty())
    kit::inlineStatus(s.banner.c_str(), kit::Tone::Neutral);
  if (flow && s.overlayPath.empty())
    kit::inlineStatus(
        "This run returned numerical results without a display field. "
        "Pressure coloring, streamlines and velocity slices are unavailable; "
        "the original model is shown. Numerical results remain available below.",
        kit::Tone::Warn);

  if (peakMasked)
    kit::dimText(atWelds
                     ? "Peak stress and safety factor leave out the strip under each weld bead. Welds have "
                       "their own check. At fixed faces they are read from the stress just outside them."
                     : "At fixed faces, the peak stress is read from the stress just outside them. "
                       "The color scale and surface probes can read higher there.");

  drawResultAnalysis(st, s);

  // ---- 3. key metrics, right under the headline: the numbers the chips do
  // not carry (fatigue renders its own multi-theory view below)
  if (isStatic) {
    auto stress = [&](const char *key) {
      return kit::fmtQuantity(num(key, 0.0) * u.stressFromMpa, stressU);
    };
    // A key/value row with a hover explanation (keyValueRowId has no tip).
    auto rowWithTip = [](const char *id, const char *label,
                         const std::string &value, const char *tip) {
      const ImVec2 rowMin = ImGui::GetCursorScreenPos();
      const float rowW = ImGui::GetContentRegionAvail().x;
      kit::keyValueRowId(id, label, value.c_str());
      const ImVec2 rowMax(rowMin.x + rowW, ImGui::GetCursorScreenPos().y);
      if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(rowMin, rowMax))
        kit::tooltip(tip);
    };
    // The headline peak reads the stress at ideal fixtures from outside the two
    // element rings that follow the mesh; the nodal colormap shows those too. Show the nodal peak
    // so the legend maximum never silently contradicts the headline.
    if (kit::cardBegin("metrics", "Key results", "results")) {
      const auto body = s.advResult.is_object() ? s.advResult.value("body_load", nlohmann::json()) : nlohmann::json();
      double grams = 0.0, attached = 0.0;
      if (finiteNumber(body, "mass_g", grams)) {
        finiteNumber(body, "attached_g", attached);
        rowWithTip("pulled_mass", attached > 0.0 ? "Mass, with attached" : "Mass",
                   kit::fmtQuantity((grams + attached) * 1e-3 * (u.us ? 2.20462262 : 1.0), u.us ? "lb" : "kg"),
                   "What its weight or rotation pulls on. Check it: a wrong density makes this load wrong.");
        double force = 0.0;
        for (const auto &v : body.value("force_n", nlohmann::json::array()))
          if (v.is_number()) force += v.get<double>() * v.get<double>();
        rowWithTip("pulled_force", "Pull on it, in total", kit::fmtQuantity(std::sqrt(force) * u.forceFromN, kit::unitText(u.force)),
                   "The sum of the forces of weight and rotation. A balanced rotor has none, and is loaded all the same.");
      }
      if (const std::string heat = heatRange(s.advResult, "temperature_load"); !heat.empty())
        rowWithTip("part_heat", "Temperature", heat,
                   "Of the part, while it is stressed. The plot shows it under Viewport field, Temperature.");
      if (peakMasked)
        rowWithTip("fixtures", atWelds ? "Peak incl. weld lines" : "Peak incl. fixtures",
                   stress("max_von_mises_raw_mpa"),
                   atWelds
                       ? "Highest nodal von Mises stress, including the nodes beside fixed faces and under weld "
                         "beads; the color legend shows it. The bead is not in the mesh, so the stress at its "
                         "line grows as the mesh gets finer."
                       : "Highest nodal von Mises stress, including the nodes beside "
                   "fixed faces; the color legend shows it. An ideal clamp "
                   "makes the stress there depend on the mesh, so the peak "
                   "stress chip reads it from just outside.");
      // Shear: tau_max = (P1 - P3) / 2. The solver's max_tresca_mpa is the
      // Tresca stress INTENSITY P1 - P3 (2 x tau_max, always >= von Mises), so
      // it is shown under that name and never passed off as a shear stress.
      if (sm.contains("max_shear_mpa"))
        rowWithTip("shear", "Max shear stress", stress("max_shear_mpa"),
                   "Largest (P1 - P3) / 2, away from fixed faces like the "
                   "peak stress chip.");
      if (sm.contains("max_tresca_mpa"))
        rowWithTip("tresca", "Tresca stress intensity", stress("max_tresca_mpa"),
                   "Largest P1 - P3 (twice the max shear stress), including "
                   "the nodes beside fixed faces. The Tresca criterion compares "
                   "it with yield strength; it is always at least the von Mises "
                   "stress at the same point.");
      if (sm.contains("max_principal_mpa"))
        kit::keyValueRowId("p1", "Max principal (P1)",
                           stress("max_principal_mpa").c_str());
      if (sm.contains("min_principal_mpa"))
        kit::keyValueRowId("p3", "Min principal (P3)",
                           stress("min_principal_mpa").c_str());
      kit::keyValueRowId(
          "disp", "Max displacement",
          kit::fmtQuantity(num("max_disp_mm", 0.0) * u.lenFromMm, lenU).c_str());
      static constexpr struct {
        const char *key, *name;
        int kind;  // 0 stress, 1 length
      } kLoose[] = {{"max_von_mises_mpa", "Peak stress", 0},
                    {"max_von_mises_raw_mpa", "Peak incl. fixtures", 0},
                    {"max_shear_mpa", "Max shear stress", 0},
                    {"max_tresca_mpa", "Tresca stress intensity", 0},
                    {"max_principal_mpa", "Max principal (P1)", 0},
                    {"min_principal_mpa", "Min principal (P3)", 0},
                    {"max_disp_mm", "Max displacement", 1}};
      bool heading = false;
      for (const auto &row : kLoose) {
        if (!loosenote::affected(sm, row.key)) continue;
        if (std::string(row.key) == "max_von_mises_raw_mpa" && !peakMasked) continue;
        if (!heading)
          kit::dimText((std::string("Values ") + loosenote::words(sm, row.key).where +
                        ", and the same value elsewhere:").c_str());
        heading = true;
        const auto rest = loosenote::elsewhere(sm, row.key);
        const double scale = row.kind == 0 ? u.stressFromMpa : u.lenFromMm;
        const char *unit = row.kind == 0 ? stressU : lenU;
        kit::keyValueRowId((std::string("loose_") + row.key).c_str(), row.name,
                           (kit::fmtQuantity(num(row.key, 0.0) * scale, unit) + ", elsewhere " +
                            (rest ? kit::fmtQuantity(*rest * scale, unit) : std::string("none")))
                               .c_str(), kit::Tone::Warn);
        if (const auto at = loosenote::placeText(sm, "at_mm", row.key); !at.empty())
          kit::dimText(("Marked: " + at).c_str());
        if (const auto at = loosenote::placeText(sm, "elsewhere_at_mm", row.key); !at.empty())
          kit::dimText(("Elsewhere: " + at).c_str());
      }
    }
    kit::cardEnd();
    if (s.advResult.is_object() && s.advResult.contains("reactions") && s.advResult["reactions"].is_object())
      drawSupports({{"At rest", s.advResult["reactions"].value("supports", nlohmann::json())}}, u.us);
    drawJointResults(st, s);
  } else if (s.type == StudyType::Modal) {
    std::vector<kit::KeyValueItem> rows;
    const auto high = s.advResult.is_object() ? s.advResult.value("mesh_error_percent", nlohmann::json()) : nlohmann::json();
    const auto joint = s.advResult.is_object() ? s.advResult.value("joint", nlohmann::json()) : nlohmann::json();
    const auto joined = joint.is_object() ? joint.value("joined_hz", nlohmann::json()) : nlohmann::json();
    bool range = false;
    for (size_t i = 0; i < std::min(s.freqs.size(), kModeRows); ++i) {
      std::string hz = kit::fmtQuantity(s.freqs[i], "Hz");
      if (i < joined.size() && joined[i].is_number() && joined[i].get<double>() > 1.03 * s.freqs[i]) {
        hz = kit::fmtValue(s.freqs[i]) + " to " + kit::fmtQuantity(joined[i].get<double>(), "Hz");
        range = true;
      }
      if (i < high.size() && high[i].is_number() && high[i].get<double>() >= 0.5)
        hz += ", about " + kit::fmtValue(high[i].get<double>(), 2) + " % high";
      rows.push_back({"Mode " + std::to_string(i + 1), hz});
    }
    if (s.freqs.size() > kModeRows)
      rows.push_back({"Up to mode " + std::to_string(s.freqs.size()), kit::fmtQuantity(s.freqs.back(), "Hz")});
    // The load they hold for: another one gives other frequencies.
    const auto load = s.advResult.is_object() ? s.advResult.value("steady_load", nlohmann::json()) : nlohmann::json();
    double moved = 0.0;
    if (finiteNumber(load, "max_disp_mm", moved)) {
      double force = 0.0;
      for (const auto &v : load.value("force_n", nlohmann::json::array()))
        if (v.is_number()) force += v.get<double>() * v.get<double>();
      if (force > 0.0) rows.push_back({"Under a load of", kit::fmtQuantity(std::sqrt(force) * u.forceFromN, kit::unitText(u.force))});
      rows.push_back({force > 0.0 ? "Which moves it" : "Moved by its load", kit::fmtQuantity(moved * u.lenFromMm, kit::unitText(u.len))});
      if (double rpm = 0.0; finiteNumber(load, "rpm", rpm)) rows.push_back({"Turning at", kit::fmtQuantity(rpm, "rpm")});
      if (const std::string heat = heatRange(s.advResult, "temperature_load"); !heat.empty()) rows.push_back({"At", heat});
    }
    kit::keyValueCard("metrics", "Natural frequencies", "study_modal", rows);
    if (range)
      kit::dimText("A range: from the joint pressed together only around its bolts to joined all over. A real one lies between.");
    if (s.freqs.size() > kModeRows)
      kit::dimText("\"Mode shape\" in the Viewport card lists every frequency.");
    drawMovingMass(s);
    drawJointResults(st, s);
  } else if (thermalFlow) {
    // Thermal / CHT result: cpMin/cpMax carry the surface (or solid)
    // temperature range; max and inlet are headline chips.
    const bool part = s.flowThermalType == 1;
    kit::keyValueCard("metrics", "Temperatures", "study_thermal",
                      {{part ? "Part temp (min)" : "Surface temp (min)",
                        kit::fmtQuantity(s.cpMin, degC)}});
  } else if (flow) {
    // Drag, Cd and L/D are headline chips; Reynolds is in the verdict line.
    std::vector<kit::KeyValueItem> rows;
    if (!s.dragError.empty())
      rows.push_back({"Drag error", s.dragError});
    rows.push_back({"Lift", withError(s.liftN, s.liftError, "N")});
    rows.push_back({"Side force", withError(s.sideN, s.sideError, "N")});
    const bool noLift = savedresult::likeZero(s.liftN, s.liftError);
    const bool noSide = savedresult::likeZero(s.sideN, s.sideError);
    if (noLift || noSide)
      rows.push_back({"Cannot be told from 0", noLift && noSide ? "Lift, side force"
                                               : noLift         ? "Lift"
                                                                : "Side force"});
    // Cl is lift over the same pressure and area as Cd is drag.
    rows.push_back({"Lift coefficient (Cl)",
                    withError(s.cl, s.liftError < 0.0 || s.dragN == 0.0
                                        ? -1.0
                                        : s.liftError * std::fabs(s.cd / s.dragN))});
    rows.push_back({s.flowRefAreaMm2 > 0 ? "Reference area" : "Frontal area",
                    kit::fmtQuantity(s.refAreaMm2 > 0 ? s.refAreaMm2 : s.frontalMm2,
                                     kit::unitText(kit::Unit::mm2))});
    kit::keyValueCard("metrics", "Forces & coefficients", "study_flow", rows);
  }

  drawViewportCard(st, s);

  // ---- 5. details: adaptive convergence history
  drawRanges(s, u);
  if (isStatic && !s.adaptPasses.empty()) {
    if (kit::cardBegin("adaptive", "Adaptive refinement")) {
      kit::keyValueRowId("eta", "Global error indicator",
                         kit::fmtValue(s.adaptGlobalEta, 3).c_str(),
                         adaptShort ? kit::Tone::Warn : kit::Tone::Neutral);
      if (!s.adaptStopReason.empty()) {
        // Engine stop tokens -> words; the engine's detail (after ':') goes in
        // the tooltip, never into the row.
        const std::string &why = s.adaptStopReason;
        const char *label = why.rfind("eta_target_met", 0) == 0 ? "Global target met"
                            : why.rfind("pass_budget_exhausted", 0) == 0
                                ? "Pass limit reached"
                            : why.rfind("refinement_exhausted", 0) == 0
                                ? "Mesh could not refine further"
                                : "Stopped early";
        const ImVec2 rowMin = ImGui::GetCursorScreenPos();
        const float rowW = ImGui::GetContentRegionAvail().x;
        kit::keyValueRowId("stop", "Stopped because", label);
        const ImVec2 rowMax(rowMin.x + rowW, ImGui::GetCursorScreenPos().y);
        const size_t colon = why.find(':');
        if (colon != std::string::npos && colon + 1 < why.size() &&
            ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(rowMin, rowMax)) {
          const size_t from = why.find_first_not_of(' ', colon + 1);
          kit::tooltip(why.substr(from == std::string::npos ? colon + 1 : from).c_str());
        }
      }
      std::vector<kit::MetricRow> rows;
      rows.reserve(s.adaptPasses.size());
      for (const auto &pass : s.adaptPasses)
        rows.push_back({std::to_string(pass.pass), "",
                        {{groupedCount((uint64_t)std::max(0, pass.nElems))},
                         {kit::fmtValue(pass.globalEta, 3)}}});
      kit::metricTable("passes", {"Elements", "Indicator"}, rows, "Pass");
    }
    kit::cardEnd();
  }

  // ---- 6. plots
  if (s.type == StudyType::Fatigue) {
    // A setup edit clears the result, so this is the size the run used.
    kit::dimText(("Section size " + kit::fmtQuantity(s.fatigueSizeMm * u.lenFromMm, kit::unitText(u.len)) +
                  " (entered in the setup, not measured from the part), size factor kb " +
                  kit::fmtValue(marin_kb(s.fatigueSizeMm, s.fatigueLoadCase), 3) + ".").c_str());
    drawFatigueGraphs(st, s);
  }
  if (flow && !s.dragTrace.empty()) {
    // The live trace is thinned at ingestion so a long run cannot grow it
    // without bound; say so rather than implying every iteration is plotted.
    if (s.dragTraceStride > 1) {
      const std::string note =
          "Showing " + groupedCount((uint64_t)s.dragTrace.size()) + " of " +
          groupedCount(s.dragTraceTotal) + " iterations (1 in " +
          std::to_string(s.dragTraceStride) + ").";
      kit::dimText(note.c_str());
    }
  }

  // ---- 7. provenance, collapsed
  drawMeshSolverCard(s);
  drawAdvisorDisclosure(s);
}

// Field or mode selector and display toggles of the result shown in the viewport.
void SimManager::drawViewportCard(AppState &st, Study &s) {
  const bool flow = isFlowFamily(s.type);
  const bool hasFlowPlot = flow && !s.overlayPath.empty();
  const bool hasFields =
      isStaticFamily(s.type) || s.type == StudyType::Fatigue || hasFlowPlot;
  const bool hasDeform = !flow && st.docMeshHasDisp && st.renderer;
  // Switching a field or mode reloads the plot, which picks the automatic exaggeration. Keep a
  // scale the user chose (Off, 1x, or a custom one).
  const auto show = [&](const std::string &chunk) {
    const float scale = st.renderer ? st.renderer->deformScale() : 0.0f;
    const bool chosen = hasDeform && scale != st.dispScaleHint;
    st.activeScalarField = chunk;
    applyResultField(st, s);
    if (chosen) st.renderer->setDeformScale(scale);
  };
  if (disclosureCardBegin("view", "Viewport", "display_shaded", true)) {
    kit::FieldGroup group("view_fields", "Viewport field");
    if (hasFields) {
      const ResultField *arr = isStaticFamily(s.type)           ? kStaticFields
                               : (s.type == StudyType::Fatigue) ? kFatigueFields
                                                                : kFlowFields;
      const int n = isStaticFamily(s.type)           ? kNStaticFields
                    : (s.type == StudyType::Fatigue) ? kNFatigueFields
                                                     : kNFlowFields;
      // Flow/thermal results only offer the fields they carry (aero ->
      // pressure_cp/velocity; thermal/CHT -> temperature/velocity); FEA
      // studies expose their full field set.
      std::vector<int> idx;
      std::vector<const char *> labels;
      for (int i = 0; i < n; ++i)
        if (flow ? flowFieldPresent(s.flowFields, arr[i].chunk)
                 : !hasYieldField(s, arr[i].chunk) ? false
                 : (draftNote(s).empty() && loosenote::noSafetyFactor(s.resultSummary).empty()) ||
                       !lowIsBad(arr[i].chunk)) {
          idx.push_back(i);
          labels.push_back(arr[i].label);
        }
      int cur = 0;
      for (int k = 0; k < (int)idx.size(); ++k)
        if (st.activeScalarField == arr[idx[k]].chunk)
          cur = k;
      if (!labels.empty() &&
          kit::fieldEnum("field", "Viewport field", &cur, labels.data(),
                         (int)labels.size(),
                         kit::FieldOpts().withTip(
                             "Which result field colors the model. Switching "
                             "is instant: the same result is re-colored, no "
                             "re-solve."))) {
        if (flow) {
          showResultField(st, arr[idx[cur]].chunk);
          rebuildFlowLines(st, s);
        } else {
          show(arr[idx[cur]].chunk);
        }
      }
    }
    if (s.type == StudyType::Modal || s.type == StudyType::Buckling ||
        ((s.type == StudyType::ThermalFea || s.type == StudyType::FreqResponse) && st.docMeshFields.size() > 1)) {
      // One entry per mode shape (or temperature field) the result holds.
      std::vector<std::string> names;
      int cur = 0;
      for (size_t i = 0; i < st.docMeshFields.size(); ++i) {
        const std::string &chunk = st.docMeshFields[i];
        std::string label, unit;
        double fromSI = 1.0, factor = 0.0;
        fieldMeta(st, chunk, label, unit, fromSI);
        const size_t mode = (size_t)shapeModeOf(chunk);
        if (s.type == StudyType::Modal && mode && mode <= s.freqs.size())
          label += ": " + kit::fmtQuantity(s.freqs[mode - 1], "Hz", 4);
        else if (s.type == StudyType::Buckling && mode && s.advResult.contains("modes") &&
                 mode <= s.advResult["modes"].size() &&
                 finiteNumber(s.advResult["modes"][mode - 1], "load_factor", factor))
          label += ": load factor " + kit::fmtValue(factor, 4);
        names.push_back(std::move(label));
        if (chunk == st.activeScalarField) cur = (int)i;
      }
      std::vector<const char *> labels;
      for (const auto &name : names) labels.push_back(name.c_str());
      const bool shapes = s.type == StudyType::Modal || s.type == StudyType::Buckling;
      if (!labels.empty() &&
          kit::fieldEnum("shape", shapes ? "Mode shape" : "Viewport field", &cur, labels.data(),
                         (int)labels.size(),
                         kit::FieldOpts().withTip(
                             shapes ? "Which mode is drawn. A mode has a shape but no size: the "
                                      "colors compare points of one mode, they are not millimetres."
                             : s.type == StudyType::FreqResponse
                                    ? "The highest stress of each point in one cycle of the steady vibration, or "
                                      "three times its root mean square in the random one."
                                    : "The final temperature, or the highest temperature each point "
                                      "reached during the run.")))
        show(st.docMeshFields[cur]);
    }
    if (kit::fieldCheckbox(
            "colormap", "Show colormap", &st.colormapOn,
            kit::FieldOpts()
                .withDisabled(flow && (!hasFlowPlot || st.activeScalarField == "velocity"),
                              hasFlowPlot ? "The lines show the velocity, not the body."
                                          : "This run has no display field.")
                .withTip(
                flow ? "Color the model by the selected field (Cp or "
                       "temperature; velocity shows on the slices)."
                     : "Color the model by the selected result field.")))
      applyColormapToggle(st);
    kit::fieldCheckbox("conditions", "Show supports and loads", &showConditions_,
                       kit::FieldOpts().withTip(
                           "Mark what holds the part and what acts on it over the result."));
    if (st.renderer && st.renderer->hasMeshEdges()) {
      bool edges = st.renderer->meshEdges();
      if (kit::fieldCheckbox("mesh_edges", "Show mesh edges", &edges,
                             kit::FieldOpts().withTip(
                                 "Draw the elements the solver used over the result.")))
        st.renderer->setMeshEdges(edges);
    }
    if (flow) {
      const bool lines = kit::fieldCheckbox("streamlines", "Show streamlines",
                             &flowShowStreamlines_,
                             kit::FieldOpts()
                                 .withDisabled(!hasFlowPlot, "This run has no streamlines.")
                                 .withTip(
                                 "Trace the flow as speed-colored streamlines "
                                 "over the model."));
      audit::nameItem(ImGui::GetItemID(), "Show streamlines");
      if (lines) rebuildFlowLines(st, s);
      const bool slices = kit::fieldCheckbox("slices", "Show velocity slices", &flowShowSlices_,
                             kit::FieldOpts()
                                 .withDisabled(!hasFlowPlot, "This run has no velocity slices.")
                                 .withTip(
                                 "The velocity in the upright plane through the "
                                 "middle of the model, along the flow. Each short "
                                 "line points the way the fluid moves; its color "
                                 "is the speed."));
      audit::nameItem(ImGui::GetItemID(), "Show velocity slices");
      if (slices) rebuildFlowLines(st, s);
    }
    if (hasDeform) {
      // Deformation: the presets are the primary control (Auto = the suggested
      // visible exaggeration; 1x = real displacement; Off = undeformed); the
      // slider below sets a custom exaggeration. Its range always contains
      // every preset and the current scale, so drawing it never clamps
      // (mutates) the view.
      const float autoS = st.dispScaleHint > 0 ? st.dispScaleHint : 1.0f;
      const std::string tip =
          "How the deformed shape is drawn. Auto (" + kit::fmtValue(autoS, 3) +
          "\xc3\x97) picks a visible scale; 1\xc3\x97 is the true-scale "
          "displacement; Off shows the undeformed model.";
      static const char *const kPresets[] = {"Auto", "1\xc3\x97", "Off"};
      static const char *const kPresetTips[] = {
          "Suggested visible exaggeration.", "True-scale displacement.",
          "Undeformed model."};
      const float cur = st.renderer->deformScale();
      int preset = cur == autoS ? 0 : cur == 1.0f ? 1 : cur == 0.0f ? 2 : -1;
      const float w = kit::fieldBegin("deform_preset", "Deformation",
                                      kit::FieldOpts().withTip(tip.c_str()));
      if (kit::segmented("presets", kPresets, 3, &preset, w, kPresetTips))
        st.renderer->setDeformScale(preset == 0   ? autoS
                                    : preset == 1 ? 1.0f
                                                  : 0.0f);
      kit::fieldEnd();
      float scale = st.renderer->deformScale();
      const float maxScale = std::max({autoS * 2.0f, 1.0f, scale});
      kit::fieldSlider("deform", "Exaggeration", &scale, 0.0f, maxScale,
                       kit::FieldOpts()
                           .withUnit("\xc3\x97")
                           .withSigFigs(3)
                           .withTip("Drag for a custom exaggeration of the "
                                    "deformed shape (0 = undeformed)."));
      if (scale != st.renderer->deformScale())
        st.renderer->setDeformScale(scale);
    }
    if (flow && flowLinesBuiltFor_ == s.id && flowSegStride_ > 1) {
      const std::string note =
          "Line overlay shows " + groupedCount((uint64_t)flowSegsShown_) +
          " of " + groupedCount((uint64_t)flowSegsTotal_) + " segments (1 in " +
          std::to_string(flowSegStride_) + ") to stay inside the display budget.";
      kit::dimText(note.c_str());
    }
  }
  kit::cardEnd();
}

bool SimManager::resultFilm(AppState &st, simanim::Film &film) {
  if (sel_ < 0 || sel_ >= (int)studies_.size()) return false;
  const Study &s = studies_[sel_];
  return s.type == StudyType::Motion ? motionFilm(st, s, film) : animation_.film(st, s, film);
}

void SimManager::drawProvenance(const nlohmann::json &result) {
  if (!result.is_object() || !result.contains("simhandoff") ||
      !result["simhandoff"].is_object())
    return;
  const auto &env = result["simhandoff"];
  std::string src = "?";
  if (env.contains("source") && env["source"].is_object())
    src = env["source"].value("domain", std::string("?")) + "/" +
          env["source"].value("tool", std::string("?"));
  // Callers may show several envelopes in one pane (handoff result + heatsink
  // pick): scope by the payload's address, which is a stable member.
  ImGui::PushID(&result);
  if (disclosureCardBegin("provenance", "Provenance")) {
    kit::keyValueRowId("coupling", "Coupling",
                       env.value("coupling", std::string("?")).c_str());
    kit::keyValueRowId("source", "Source", src.c_str());
    kit::keyValueRowId("schema", "Envelope", "aicad.simhandoff/1");
    kit::keyValueRowId("id", "Envelope id",
                       env.value("id", std::string("?")).c_str(),
                       kit::Tone::Neutral, true);
  }
  kit::cardEnd();
  ImGui::PopID();
}

// ---------------------------------------------------------------- advanced
// results block

void SimManager::drawAdvancedResults(AppState &st, Study &s) {
  if (!s.hasResult) {
    if (advRunning_ && advRunningStudyId_ == s.id)
      kit::spinner(advStage_.empty() ? "Solving\xe2\x80\xa6" : advStage_.c_str());
    else
      drawResultsEmpty(st, s);
    return;
  }
  const UnitSys u = unitSys(st);
  const char *forceU = kit::unitText(u.force);
  const char *degC = kit::unitText(kit::Unit::DegC);
  const nlohmann::json &res = s.advResult;
  const bool haveRes = res.is_object();

  // ---- headline outcome (numbers once: chips here, the rest in the cards
  // below; the verdict is words, never the raw engine summary string)
  {
    kit::Status status = kit::Status::Done;
    std::vector<OutcomeChip> chips;
    std::string verdict;
    if (s.type == StudyType::Buckling && haveRes && res.contains("modes") &&
        res["modes"].is_array() && !res["modes"].empty()) {
      double f1 = 0.0;
      if (finiteNumber(res["modes"][0], "load_factor", f1)) {
        // Critical load = factor x applied load: a factor below 1 buckles
        // before the applied load is reached.
        const bool buckles = f1 > 0.0 && f1 < 1.0;
        status = buckles ? kit::Status::Failed : kit::Status::Done;
        chips.push_back({"First load factor", kit::fmtValue(f1, 3),
                         buckles ? kit::Tone::Err : kit::Tone::Ok,
                         "Critical load = load factor \xc3\x97 applied load."});
        double factor = 0.0;
        if (const int shown = shapeModeOf(st.activeScalarField); shown > 1 && shown <= (int)res["modes"].size() &&
            finiteNumber(res["modes"][shown - 1], "load_factor", factor))
          chips.push_back({"Shown: mode " + std::to_string(shown), "factor " + kit::fmtValue(factor, 4)});
        verdict = buckles ? "Buckles before the applied load is reached."
                          : "Stable at the applied load.";
        if (double yieldsAt = 0.0; finiteNumber(res, "yield_load_factor", yieldsAt)) {
          const bool first = yieldsAt < f1, now = yieldsAt < 1.0;
          chips.push_back({"Yield load factor", kit::fmtValue(yieldsAt, 3),
                           now ? kit::Tone::Err : first ? kit::Tone::Warn : kit::Tone::Ok,
                           "The part yields at this many times the applied load. A buckling factor "
                           "above it does not hold, because it is that of a part that stays elastic."});
          if (now) {
            status = kit::Status::Failed;
            verdict = "Yields before the applied load is reached.";
          } else if (first) {
            verdict = "Stable at the applied load. With more load the part yields before it buckles, "
                      "so yielding sets the limit.";
          }
        }
        if (double design = 0.0; finiteNumber(res, "design_load_factor", design) && design < 0.98 * f1) {
          const auto wall = res.value("curved_wall", nlohmann::json());
          chips.push_back({"Real part", "about " + kit::fmtValue(design, 3), design < 1.0 ? kit::Tone::Err : kit::Tone::Warn,
                           wall.is_object() ? "The load factor to judge a real part by. The factors are those of a perfect one, and "
                                              "thin curved walls buckle sooner because they are never perfectly round."
                                            : "The load factor to judge a real part by. Buckling and yielding lower each other "
                                              "when they lie close together."});
          if (design < 1.0 && status != kit::Status::Failed) {
            status = kit::Status::Failed;
            verdict = "Only a perfect part would be stable. A real one may buckle at the applied load.";
          }
        }
        if (double tooHigh = 0.0; finiteNumber(res, "mesh_error_percent", tooHigh))
          chips.push_back({"Mesh error", "about +" + kit::fmtValue(tooHigh, 2) + " %",
                           tooHigh > 3.0 ? kit::Tone::Warn : kit::Tone::Neutral,
                           "How much too high the first load factor reads because of the mesh. An "
                           "estimate; smaller elements lower it."});
        if (const std::string noVerdict = loosenote::noSafetyFactor(res); !noVerdict.empty()) {
          status = kit::Status::Failed;
          chips[0].tone = kit::Tone::Warn;
          verdict = noVerdict + ". No verdict can be given.";
        }
      }
    } else if (s.type == StudyType::FreqResponse && !s.frAccel.empty()) {
      const vibration::Limits limits =
          vibration::limits(haveRes ? res.value("verdict", nlohmann::json()) : nlohmann::json());
      const auto tone = [&](bool over) { return over ? kit::Tone::Err : kit::Tone::Neutral; };
      const auto peakIt = std::max_element(s.frAccel.begin(), s.frAccel.end());
      const vibration::Strength strength =
          vibration::strength(haveRes ? res.value("shaking", nlohmann::json()) : nlohmann::json());
      if (strength.fos)
        chips.push_back({"Safety factor", factorText(*strength.fos),
                         *strength.fos < 1.0 ? kit::Tone::Err : kit::Tone::Ok,
                         vibration::loaded(res["shaking"])
                             ? "Yield strength against the highest stress while the part shakes, with that of the "
                               "study's steady loads and tightened bolts."
                             : "Yield strength against the highest stress while the part shakes. The part's weight and "
                               "the pull of bolts are not in it."});
      const nlohmann::json shaken = haveRes ? res.value("shaking", nlohmann::json()) : nlohmann::json();
      const bool besideHeld = vibration::directionalFactor(shaken, "fos_raw").value_or(1.0) < 1.0; // over its strength there
      if (const auto own = vibration::directionalFactor(shaken))
        chips.push_back({strength.fos ? "Safety factor, layers" : "Safety factor", factorText(*own), *own < 1.0 ? kit::Tone::Err : besideHeld ? kit::Tone::Warn : kit::Tone::Ok,
                         "For cores, plies and thin facings: the strength in each direction, or the compression at which a facing may wrinkle, against the highest stress while the part shakes."});
      if (strength.endures)
        chips.push_back({"Endless-life factor", factorText(*strength.endures),
                         strength.open ? kit::Tone::Neutral : *strength.endures >= 1.0 ? kit::Tone::Ok : strength.fails ? kit::Tone::Err : kit::Tone::Neutral,
                         "What the material stands for ever, with a machined surface, against the highest stress "
                         "while the part shakes. Steady tension lowers it. Below 1 it cracks after some time."});
      if (strength.life)
        chips.push_back({"Cracks after", vibration::timeText(*strength.life),
                         !strength.lives ? kit::Tone::Neutral : *strength.lives < vibration::kLives ? kit::Tone::Err : kit::Tone::Ok,
                         "How long the part lasts under the random vibration. It is an estimate: a stress a quarter "
                         "higher makes it three to five times shorter. It should be at least four times as long as the vibration."});
      if (strength.sweeps)
        chips.push_back({"Cracks after", vibration::countText(*strength.sweeps) + " sweeps",
                         !strength.sweepLives ? kit::Tone::Neutral : *strength.sweepLives < vibration::kLives ? kit::Tone::Err : kit::Tone::Ok,
                         "How many sweeps of the sine the part lasts. It is an estimate: a stress a quarter higher makes it "
                         "three to five times fewer. It should be at least four times as many as there are."});
      chips.push_back({"Peak response",
                       kit::fmtQuantity(*peakIt, kit::unitText(kit::Unit::gAccel)), tone(limits.peakOver)});
      const size_t at = (size_t)(peakIt - s.frAccel.begin());
      if (at < s.frSweep.size())
        verdict = "Peak response at " +
                  kit::fmtQuantity(s.frSweep[at], kit::unitText(kit::Unit::Hz)) + ".";
      double grms = 0.0;
      if (haveRes && res.contains("random") && finiteNumber(res["random"], "total_grms", grms))
        chips.push_back({"Random response", kit::fmtQuantity(grms, kit::unitText(kit::Unit::gAccel)),
                         tone(limits.randomOver),
                         "Overall (RMS) acceleration at the point that moves most, in the random vibration "
                         "entered."});
      if (!strength.text.empty())
        verdict = strength.text + " " + verdict;
      if (!limits.text.empty())
        verdict = limits.text + " " + verdict;
      const auto [joint, says] = vibration::joint(haveRes ? res.value("shaking", nlohmann::json()) : nlohmann::json());
      if (joint == "fail" || besideHeld || (strength.text.empty() && !says.empty()))
        verdict = says + " " + verdict;
      if (limits.over || limits.open || strength.fails || joint == "fail")
        status = kit::Status::Failed;
      else if (strength.open)
        status = kit::Status::Retry;
    } else if (s.type == StudyType::ThermalFea && haveRes) {
      const auto sm = res.value("summary", nlohmann::json::object());
      double tmax = 0.0;
      if (sm.is_object() && finiteNumber(sm, "max_temp_c", tmax))
        chips.push_back({loosenote::affected(sm, "max_temp_c") ? "Max temp, on a loose element"
                                                               : "Max temp",
                         kit::fmtQuantity(tmax, degC)});
      if (const auto rest = loosenote::elsewhere(sm, "max_temp_c"))
        chips.push_back({"Max temp elsewhere", kit::fmtQuantity(*rest, degC),
                         kit::Tone::Neutral, loosenote::words(sm, "max_temp_c").why});
    }
    addElementsChip(chips, s);
    drawOutcomeCard(status, chips, verdict);
  }
  drawEngineWarnings(s.warnings);

  drawResultAnalysis(st, s);
  if (s.type == StudyType::Buckling && haveRes) {
    if (res.contains("modes") && res["modes"].is_array()) {
      const auto &modes = res["modes"];
      // The load at factor 1: one pressure when that is all there is, else the force the loads add up
      // to. Loads that balance each other, like the pressure round a closed tank, have neither.
      double reference = 0.0;
      const bool isPressure = finiteNumber(res, "reference_pressure_mpa", reference);
      const bool hasReference = isPressure || (finiteNumber(res, "critical_load_n", reference) &&
                                               finiteNumber(res, "reference_load_n", reference));
      // Shape shares go in the mode-name tooltip; build every string first so
      // the rows' tooltip pointers stay valid through the table call.
      std::vector<std::string> tips(modes.size());
      for (size_t i = 0; i < modes.size(); ++i)
        if (modes[i].contains("participation") &&
            modes[i]["participation"].is_object()) {
          const auto &p = modes[i]["participation"];
          tips[i] = "Directional shape share: X " +
                    kit::fmtValue(p.value("x", 0.0) * 100.0, 3) + "%, Y " +
                    kit::fmtValue(p.value("y", 0.0) * 100.0, 3) + "%, Z " +
                    kit::fmtValue(p.value("z", 0.0) * 100.0, 3) + "%.";
        }
      std::vector<kit::MetricRow> rows;
      for (size_t i = 0; i < modes.size(); ++i) {
        double factor = 0.0;
        if (!finiteNumber(modes[i], "load_factor", factor))
          continue;
        kit::MetricRow r;
        r.metric = "Mode " + std::to_string(i + 1);
        r.values = {{kit::fmtValue(factor, 4),
                     factor > 0.0 && factor < 1.0 ? kit::Tone::Err
                                                  : kit::Tone::Neutral}};
        if (hasReference)
          r.values.push_back({isPressure
                                  ? kit::fmtQuantity(factor * reference * u.stressFromMpa, kit::unitText(u.stress))
                                  : kit::fmtQuantity(factor * reference * u.forceFromN, forceU)});
        r.tooltip = tips[i].empty() ? nullptr : tips[i].c_str();
        rows.push_back(std::move(r));
      }
      if (kit::cardBegin("buckling", "Buckling load factors", "study_buckling")) {
        std::vector<const char *> columns = {"Load factor"};
        if (hasReference)
          columns.push_back(isPressure ? "Critical pressure" : "Critical load");
        kit::metricTable("modes", columns, rows, "Mode");
        if (const auto turns = res.value("pressure_direction", std::string()); !turns.empty())
          kit::dimText(turns == "fixed"
                           ? "The part buckles first under pressure that keeps its direction."
                           : "The part buckles first under pressure that stays square to the wall as it "
                             "moves, like that of a fluid.");
        if (const std::string hot = bucklingHeat(res); !hot.empty())
          kit::dimText(("It buckles from the heat alone when the part is at " + hot + ".").c_str());
        else if (const std::string heat = heatRange(res, "temperature_load"); !heat.empty() && !res.contains("critical_temperature"))
          kit::dimText(("The load factor multiplies the loads and the heat of " + heat + " together.").c_str());
        kit::dimText("Hover a mode for its directional shape shares (not "
                     "effective modal mass).");
      }
      kit::cardEnd();
    }
  } else if (s.type == StudyType::FreqResponse && haveRes) {
    const auto shaking = res.value("shaking", nlohmann::json::object());
    const auto axes = vibration::eachAxis(shaking);
    if (axes.size() > 1 && kit::cardBegin("each_axis", "Along each axis", "study_vibration")) {
      std::vector<kit::MetricRow> rows;
      const nlohmann::json none = nlohmann::json::object();
      for (const auto &[kind, title] : {std::pair{"sine", "steady"}, {"random", "random"}, {"shock", "shock"}})
        for (std::size_t i = 0; i < axes.size(); ++i) {
          if (!axes[i].contains(kind)) continue;
          const auto &block = axes[i][kind];
          double v = 0.0;
          kit::MetricRow row;
          row.metric = axes[i].value("name", std::string()) + ", " + title;
          row.values.push_back({finiteNumber(block, "max_von_mises_mpa", v) ? kit::fmtQuantity(v * u.stressFromMpa, kit::unitText(u.stress)) : "\xe2\x80\x94"});
          const auto fos = vibration::lowest(nlohmann::json{{kind, block}}, "min_fos");
          row.values.push_back({fos ? factorText(*fos) : "\xe2\x80\x94", fos && *fos < 1.0 ? kit::Tone::Err : kit::Tone::Neutral});
          const auto &rest = std::string_view(kind) == "sine" ? res.value("harmonic", none) : std::string_view(kind) == "random" ? res.value("random", none) : none;
          const auto each = rest.value("axes", nlohmann::json::array());
          const bool shock = std::string_view(kind) == "shock";
          const bool known = shock ? finiteNumber(block, "max_accel_g", v)
                                   : i < each.size() && finiteNumber(each[i], std::string_view(kind) == "sine" ? "peak_accel_g" : "total_grms", v);
          row.values.push_back({known ? kit::fmtQuantity(v, kit::unitText(kit::Unit::gAccel)) : "\xe2\x80\x94"});
          rows.push_back(std::move(row));
        }
      kit::metricTable("each_axis", {"Stress", "Safety", "Response"}, rows, "Axis");
      kit::dimText("Shaken along one after the other. The picture and the cards below show the hardest axis of each kind.");
    }
    if (axes.size() > 1) kit::cardEnd();
    if (const auto readings = vibration::readings(res); !readings.empty()) {
      if (kit::cardBegin("accelerometers", "Accelerometers", "study_vibration")) {
        const auto g = [](const std::optional<double> &v) { return v ? kit::fmtQuantity(*v, kit::unitText(kit::Unit::gAccel)) : std::string("\xe2\x80\x94"); };
        std::vector<kit::MetricRow> rows;
        for (const auto &one : readings) {
          kit::MetricRow row;
          row.metric = one.name;
          row.values = {{g(one.peak)}, {one.hz ? kit::fmtQuantity(*one.hz, "Hz", 4) : "\xe2\x80\x94"}, {g(one.rms)}};
          rows.push_back(std::move(row));
        }
        kit::metricTable("accelerometers", {"Peak", "At", "Random"}, rows, "Place");
        kit::dimText("What an accelerometer there would read. Random is the root mean square.");
      }
      kit::cardEnd();
    }
    for (const auto &[kind, title] : {std::pair{"sine", "Steady vibration"}, {"random", "Random vibration"}, {"shock", "Shock"}}) {
      if (!shaking.is_object() || !shaking.contains(kind)) continue;
      const auto &block = shaking[kind];
      std::vector<kit::KeyValueItem> rows;
      double v = 0.0;
      if (finiteNumber(block, "max_von_mises_mpa", v))
        rows.push_back({loosenote::affected(block, "max_von_mises_mpa")
                            ? "Peak stress, " + std::string(loosenote::words(block, "max_von_mises_mpa").where)
                            : "Peak stress",
                        kit::fmtQuantity(v * u.stressFromMpa, kit::unitText(u.stress))});
      if (block.contains("peak_parts_mpa"))
        for (const auto &[key, name] : {std::pair{"steady", "  at rest"}, {"shaking", "  by the shaking"}})
          if (finiteNumber(block["peak_parts_mpa"], key, v))
            rows.push_back({name, kit::fmtQuantity(v * u.stressFromMpa, kit::unitText(u.stress))});
      if (const auto rest = loosenote::elsewhere(block, "max_von_mises_mpa"))
        rows.push_back({"Peak stress elsewhere", kit::fmtQuantity(*rest * u.stressFromMpa, kit::unitText(u.stress))});
      // The picture shows the elements beside the supports too, where the stress is partly the rigid clamp's own error.
      double raw = 0.0;
      if (finiteNumber(block, "max_von_mises_raw_mpa", raw) && raw > 1.05 * block.value("max_von_mises_mpa", 0.0))
        rows.push_back({"Peak incl. fixtures", kit::fmtQuantity(raw * u.stressFromMpa, kit::unitText(u.stress))});
      if (finiteNumber(block, "likely_von_mises_mpa", v))
        rows.push_back({"Likely peak stress", kit::fmtQuantity(v * u.stressFromMpa, kit::unitText(u.stress))});
      if (finiteNumber(block, "max_accel_g", v))
        rows.push_back({"Largest acceleration", kit::fmtQuantity(v, kit::unitText(kit::Unit::gAccel))});
      if (finiteNumber(block, "peak_stress_hz", v))
        rows.push_back({"Frequency of the peak", kit::fmtQuantity(v, "Hz", 4)});
      if (finiteNumber(block, "max_disp_mm", v)) rows.push_back({"Largest movement", kit::fmtQuantity(v * u.lenFromMm, kit::unitText(u.len))});
      for (const auto &[key, name] : {std::pair{"min_fos", "Safety factor"}, {"endurance_fos", "Endless-life factor"}})
        if (const auto own = vibration::lowest(nlohmann::json{{kind, block}}, key))
          rows.push_back({name, factorText(*own)});
      if (const auto own = vibration::strength(nlohmann::json{{kind, block}}); own.life) {
        rows.push_back({"Cracks after", "about " + vibration::timeText(*own.life)});
        if (own.lives) rows.push_back({"Life over the time it shakes", factorText(*own.lives)});
      } else if (own.sweeps) {
        rows.push_back({"Cracks after", (*own.sweeps < 1.0 ? "" : "about ") + vibration::countText(*own.sweeps) + " sweeps"});
        if (own.sweepLives) rows.push_back({"Life over the number of sweeps", factorText(*own.sweepLives)});
      }
      if (finiteNumber(block, "peak_stress_mesh_error_percent", v))
        rows.push_back({"Mesh error of the peak", "about " + kit::fmtValue(v, 2) + " %"});
      kit::keyValueCard(kind, (title + vibration::along(shaking, block)).c_str(), "study_vibration", rows);
    }
    if (shaking.is_object() && shaking.contains("life")) {
      const auto &life = shaking["life"];
      std::vector<kit::KeyValueItem> rows;
      double v = 0.0;
      if (finiteNumber(life, "life_factor", v)) rows.push_back({"Life over all of it", factorText(v)});
      if (finiteNumber(life, "used", v)) rows.push_back({"Share of the life it takes", vibration::shareText(v)});
      const auto by = life.value("used_by", nlohmann::json::object());
      if (by.size() > 1)
        for (const auto &[key, name] : {std::pair{"sine", "  by the steady vibration"}, {"random", "  by the random vibration"}})
          if (finiteNumber(by, key, v)) rows.push_back({name, vibration::shareText(v)});
      const auto byAxis = life.value("used_by_axis", nlohmann::json::array());
      for (std::size_t i = 0; i < byAxis.size() && i < axes.size(); ++i)
        if (byAxis[i].is_number()) rows.push_back({"  along " + axes[i].value("name", std::string()), vibration::shareText(byAxis[i].get<double>())});
      if (finiteNumber(life, "used_before", v)) rows.push_back({"Share of other tests", vibration::shareText(v)});
      if (const std::string of = life.value("of", std::string()); of != "the part") rows.push_back({"Weakest", of});
      kit::keyValueCard("life", "All shaking together", "study_vibration", rows);
    }
    if (shaking.contains("random"))
      kit::dimText("Random values are three times the root mean square. The part stays below them 99.7 % of the time.");
    if (shaking.contains("shock"))
      kit::dimText("A shock spectrum does not say when each mode peaks. The peak stress takes them all at the same moment, so it is "
                   "never too low. The likely one adds them as they usually fall.");
    if (shaking.is_object()) {
      std::vector<std::pair<std::string, nlohmann::json>> held;
      for (const auto &[kind, title] : {std::pair{"sine", "Steady vibration"}, {"random", "Random vibration"}, {"shock", "Shock"}})
        for (const auto &axis : axes)
          if (axis.contains(kind)) held.push_back({title + vibration::along(shaking, axis), axis[kind].value("supports", nlohmann::json())});
      drawSupports(held, u.us);
    }
    if (vibration::loaded(shaking))
      kit::dimText(res.contains("bolts")
                       ? "Stress is that at rest, with the bolts tight, and that of the shaking together. What a bolt presses together "
                         "under its head and nut is left out. Movement is that of the shaking alone."
                       : "Stress is that of the steady load and the shaking together. Movement is that of the shaking alone.");
    if (!s.freqs.empty()) {
      std::vector<kit::KeyValueItem> rows;
      for (size_t i = 0; i < s.freqs.size(); ++i)
        rows.push_back({"Mode " + std::to_string(i + 1),
                        kit::fmtQuantity(s.freqs[i], "Hz")});
      kit::keyValueCard("modes", "Natural frequencies", "study_vibration", rows);
    }
    kit::dimText(res.value("damping_assumption", std::string()).c_str());
    if (!shaking.contains("random"))
      kit::dimText("For random vibration, enter the test spectrum under Random vibration in the study's parameters.");
    drawJointResults(st, s);
  } else if (s.type == StudyType::ThermalFea && haveRes) {
    const auto sm = res.value("summary", nlohmann::json::object());
    std::vector<kit::KeyValueItem> rows;
    double v = 0.0;
    // Max temperature is the headline chip.
    if (sm.is_object() && finiteNumber(sm, "final_max_temp_c", v))
      rows.push_back({"Final max temperature", kit::fmtQuantity(v, degC)});
    if (sm.is_object() && finiteNumber(sm, "min_temp_c", v))
      rows.push_back({"Min temperature", kit::fmtQuantity(v, degC)});
    if (res.contains("n_steps") && res["n_steps"].is_number())
      rows.push_back({"Time steps", std::to_string(res["n_steps"].get<long long>())});
    kit::keyValueCard("thermal",
                      s.thermTransient ? "Transient conduction" : "Steady conduction",
                      "study_thermal_fea", rows);
  }
  drawRanges(s, u);
  if (!s.overlayPath.empty()) drawViewportCard(st, s);
  drawMeshSolverCard(s);
  drawAdvisorDisclosure(s);
  drawProvenance(res);
}

} // namespace ui
