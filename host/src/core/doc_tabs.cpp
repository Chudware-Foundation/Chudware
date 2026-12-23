// Document tabs (multi-document) — the per-tab operations on AppState.
//
// The host stays single-document at the live DocMirror level, while every DocSession parks an
// immutable mirror snapshot, parsed tessellation, and renderer GPU buffers keyed by doc id+revision.
// Switching an unchanged already-open tab restores/binds those caches without a worker or disk
// round-trip. Changed/cold tabs clear stale geometry immediately and rebuild asynchronously.
//
// Per-document PropertyManager, sketch, evaluate, selection, visibility, and camera state are parked
// and restored with the same switch so an in-progress edit resumes in the correct document.
#include <algorithm>
#include <chrono>
#include <set>
#include <string>
#include <vector>

#include "app_state.h"

#include "../worker_client.h"
#include "../renderer.h"
#include "../render/aicm_loader.h"    // complete DocMesh for per-session parsed tess cache
#include "engine_backend.h"           // Phase 4: daemon mirror tabs detach, not doc_close
#include "engine_events.h"            // primeMirrorFromSnapshot — lock-free spectator read
#include "../ui/sketch_mode.h"        // per-document SketchMode owned by each DocSession
#include "../ui/property_manager.h"   // per-document PropertyManager owned by each DocSession
#include "../ui/asm_panels.h"        // disarm assembly pick routes before changing the active PM
#include "../ui/evaluate_dialogs.h"   // per-document EvaluateDialogs (Measure/Mass/Section) owned by DocSession
#include "../ui/sim_manager.h"        // per-document SimManager (simulation studies) owned by DocSession
#include "../ui/feature_tree.h"       // featureTreeResetTransient — clear tree statics on a tab switch
#include "../ui/ecad/ecad_panel.h"    // Wave 2: point the ECAD editor at the active Schematic/PCB tab
#include "../ui/ecad/ecad_mirror.h"   // Wave 2: complete EcadMirror type for setDocId on switch


// ---- most-recently-active tab history ---------------------------------------------------------
// Closing the ACTIVE tab returns to the tab the user was on before it (e.g. closing a board opened
// from a part must land back on that part, not on whichever tab happens to sit next to the board in
// the strip). Keys are stable per-document ids so
// they survive index shifts from erases; stale keys are skipped and pruned when looked up.
static std::vector<std::string>& tabMru() {
    static std::vector<std::string> mru;
    return mru;
}
static std::string tabMruKey(const AppState::DocTab& t) {
    if (!t.docId.empty()) return t.docId;
    if (!t.ecadDocId.empty()) return "ecad:" + t.ecadDocId;
    if (!t.drawingDocId.empty()) return "drawing:" + t.drawingDocId;
    return {};
}
static bool tabMatchesMruKey(const AppState::DocTab& t, const std::string& key) {
    if (!t.docId.empty()) return key == t.docId;
    if (!t.ecadDocId.empty())
        return key.size() == 5 + t.ecadDocId.size() && key.compare(0, 5, "ecad:") == 0 &&
               key.compare(5, std::string::npos, t.ecadDocId) == 0;
    if (!t.drawingDocId.empty())
        return key.size() == 8 + t.drawingDocId.size() && key.compare(0, 8, "drawing:") == 0 &&
               key.compare(8, std::string::npos, t.drawingDocId) == 0;
    return false;
}
// Record the CURRENTLY active tab as most recent; call before any path makes a different tab active.
static void noteLeavingTab(AppState& st) {
    if (st.activeTab < 0 || st.activeTab >= (int)st.docTabs.size()) return;
    auto& tab = st.docTabs[st.activeTab];
    if (!tab.ecadDocId.empty() && tab.ecadDocId == st.ecadDocId) {
        tab.ecadSimResults = st.ecadSimResults;
        tab.ecadSimAnalysis = st.ecadSimAnalysis;
    }
    std::string key = tabMruKey(st.docTabs[st.activeTab]);
    if (key.empty()) return;
    auto& mru = tabMru();
    mru.erase(std::remove(mru.begin(), mru.end(), key), mru.end());
    mru.insert(mru.begin(), std::move(key));
    if (mru.size() > 64) mru.resize(64);
}
// Index of the most recently active remaining tab other than `excludeKey`, or -1.
static int mostRecentTab(const AppState& st, const std::string& excludeKey) {
    auto& mru = tabMru();
    for (auto it = mru.begin(); it != mru.end();) {
        int found = -1;
        if (*it != excludeKey)
            for (int i = 0; i < (int)st.docTabs.size(); ++i)
                if (tabMatchesMruKey(st.docTabs[i], *it)) { found = i; break; }
        if (found >= 0) return found;
        if (*it == excludeKey) ++it;
        else it = mru.erase(it);   // prune closed docs
    }
    return -1;
}
// ---- DocSession (multi-document per-tab editing/display state) -------------------------------
// Defined here (not in app_state.h) so the unique_ptr members see the COMPLETE PropertyManager /
// SketchMode / EvaluateDialogs types pulled in above — app_state.h only forward-declares them.
DocSession::DocSession()
    : pm(std::make_unique<ui::PropertyManager>()),
      sketch(std::make_unique<ui::SketchMode>()),
      evaluate(std::make_unique<ui::EvaluateDialogs>()),
      sim(std::make_unique<ui::SimManager>()) {}
DocSession::~DocSession() = default;

DocSession* AppState::activeSession() {
    if (activeTab < 0 || activeTab >= (int)docTabs.size()) return nullptr;
    DocTab& t = docTabs[activeTab];
    if (t.kind != DocTab::TabKind::Part && t.kind != DocTab::TabKind::Assembly) return nullptr;
    return t.session.get();
}

void AppState::ensureTabSession(DocTab& t) {
    if (t.kind != DocTab::TabKind::Part && t.kind != DocTab::TabKind::Assembly) return;
    if (!t.session) {
        t.session = std::make_shared<DocSession>();
        // A new document's sketcher starts from the user's last grid / automatic-relations choice
        // (screenshot runs keep the built-in defaults).
        if (!shot)
            t.session->sketch->applyPreferences(settings.sketchShowGrid,
                                                settings.sketchAutoRelations);
    }
}

void AppState::reseatActiveSubsystems(DocSession* s) {
    propertyManager = s ? s->pm.get()       : fallbackPropertyManager;
    sketchMode      = s ? s->sketch.get()   : fallbackSketchMode;
    evaluateDialogs = s ? s->evaluate.get() : fallbackEvaluate;
    simManager      = s ? s->sim.get()      : fallbackSimManager;
}

// Release closed-tab sessions once nothing they own can still be touched by a pending async result.
// A DocSession's PM / sketch / evaluate capture `this` in their st.rpc completion lambdas; those run
// on the GL thread in rpc.drain(). While rpc.busy() is true a queued/undrained result may still fire
// against a retired session, so we keep it alive until the queue is fully drained. Called once per
// frame from run_gui (after the rpc drain).
void AppState::sweepRetiredSessions() {
    retiredSessions.erase(
        std::remove_if(retiredSessions.begin(), retiredSessions.end(),
                       [this](const RetiredSession& r) { return rpc.settledThrough(r.rpcSeq); }),
        retiredSessions.end());
}

// Safe JSON string accessor (local; avoids pulling the app_state.h jstr overloads here).
static std::string jtab(const nlohmann::json& o, const char* k) {
    auto it = o.find(k);
    return (it != o.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

// Re-resolve a tab index captured earlier THIS FRAME (or a prior frame, for a slow
// doc_activate) against the CURRENT docTabs vector. The bug this guards: switchToTab's
// async-activation branch closes over a raw index (rebuildTabIdx / pendingActivateTab) when
// it dispatches doc_activate, but any closeDocTab() that runs before the RPC completes —
// a real doc.closed(closed/gc/discarded/daemon) for a DIFFERENT background mirror
// (engine_events.cpp), or the user closing another tab — erases a tab and shifts every LATER
// index down by one.
// (A doc.closed(last_writer_detached) no longer closes anything: see engine_events.cpp.) closeDocTab
// keeps AppState::activeTab itself correct across that shift (its `if (idx < activeTab)
// --activeTab` fixup), but a value already captured in an in-flight lambda has no way to see
// the later erase and goes stale. Treating a stale index as "tab closed" silently drops the
// activation response — the shell already shows the new tab (switchToTab set activeTab
// and cleared the mesh before the RPC was even sent), so the user just watches the loading
// toast do nothing and the view never populates, reading as "it kicked me back". Re-resolve
// by docId (the stable identity) instead of trusting the index; only report "gone" when no
// tab holds this docId at all.
static int reresolveTabIndex(AppState& st, int idx, const std::string& docId) {
    if (idx >= 0 && idx < (int)st.docTabs.size() && st.docTabs[idx].docId == docId) return idx;
    for (int i = 0; i < (int)st.docTabs.size(); ++i)
        if (st.docTabs[i].docId == docId) return i;
    return -1;
}

// doc_ids with a "Loading <title>…" toast in flight (async switch-in rebuild pending). Re-entering
// switchToTab for the same doc while its rebuild drains must not post the toast again — dedup here,
// erased in the rebuild-completion callback.
static std::set<std::string> loadingToastInFlight;

// The display title for a document: its tree "name", else a kind-appropriate default.
static std::string docTitle(const nlohmann::json& tree, bool isAssembly) {
    std::string n = tree.is_object() ? jtab(tree, "name") : std::string();
    if (!n.empty()) return n;
    return isAssembly ? "Assembly1" : "Part1";
}

// See app_state.h: label for a tab. Prefer a human part name (handoffName / tree title) over path
// stem so AI-created parts never read as "doc-cpp…". Filename-first remains only for generic
// placeholders on path-backed tabs (opened "C:\parts\bracket.step+" with title still "Part1").
std::string AppState::DocTab::displayTitle() const {
    auto opaqueId = [](const std::string& s) {
        return s.rfind("doc-cpp", 0) == 0 || s.rfind("doc_cpp", 0) == 0;
    };
    // handoffName (MCP docs.json) beats title; skip opaque engine ids either way.
    const std::string human = !handoffName.empty() && !opaqueId(handoffName) ? handoffName
                            : (!title.empty() && !opaqueId(title) ? title : std::string());

    // Live MCP-handoff mirror: never show its on-disk name ("live", from live.step+). Label it as
    // the AI's part so the user reads "AI: bracket", not "live" / "doc-cpp…".
    // Once the user has ADOPTED it (edited it), it's their doc — drop the "AI:" prefix.
    if (aiHandoff && !userAdopted)
        return "AI: " + (human.empty() ? std::string("part") : human);

    if (!human.empty()) {
        const bool generic = (human == "Part1" || human == "Assembly1" ||
                              human == "Untitled" || human == "AI part" || human == "part");
        if (!generic) return human;
    }
    if (!path.empty()) {
        std::size_t slash = path.find_last_of("/\\");
        std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
        std::size_t dot = base.find_last_of('.');
        if (dot != std::string::npos && dot > 0) base = base.substr(0, dot);
        if (!base.empty() && !opaqueId(base)) return base;
    }
    return human.empty() ? std::string("Untitled") : human;
}

int AppState::tabIndexForActiveDoc() const {
    if (!docMirror.hasDoc()) return -1;
    const std::string& id = docMirror.docId();
    for (int i = 0; i < (int)docTabs.size(); ++i)
        if (docTabs[i].docId == id) return i;
    return -1;
}

// A superseded completion is only a hint that the worker may have advanced. Fetch the
// authoritative warm snapshot rather than adopting any part of the obsolete response.
static void queueOpsCatchup(AppState& st, const std::string& docId,
                            const std::shared_ptr<DocSession>& session) {
    if (session->opsCatchupPending || !session->opsCatchupNeeded) return;
    session->opsCatchupPending = true;
    session->opsCatchupNeeded = false;
    const uint64_t serial = session->opsCatchupSerial;
    const bool selected = st.isActiveMirrorDoc() && st.docMirror.docId() == docId;
    const int mirrorRevision = selected ? st.docMirror.revision() : -1;
    const uint64_t mutation = st.docMirror.mutationGen();
    st.rpc.call("doc_activate", {{"doc_id", docId}, {"origin", "system"}},
        [&st, docId, session, serial, selected, mirrorRevision, mutation](
            const core::RpcResult& r) {
            session->opsCatchupPending = false;
            const int idx = reresolveTabIndex(st, -1, docId);
            if (idx < 0 || st.docTabs[idx].session != session) return;
            if (serial != session->opsCatchupSerial) {
                if (session->opsCatchupNeeded) queueOpsCatchup(st, docId, session);
                return;
            }

            const auto& result = r.result;
            const bool valid = r.ok && result.is_object() && !result.contains("code") &&
                (!result.contains("rejected_tree") || result["rejected_tree"].is_null()) &&
                result.contains("revision") && result["revision"].is_number_integer() &&
                result.contains("tree") && result["tree"].is_object() &&
                result.contains("tess") && result["tess"].is_object() &&
                result["tess"].contains("aicm_path") && result["tess"]["aicm_path"].is_string() &&
                (!result.contains("doc_id") || (result["doc_id"].is_string() &&
                                                result["doc_id"] == docId));
            if (!valid) return;
            const int revision = result["revision"].get<int>();
            const std::string path = result["tess"]["aicm_path"].get<std::string>();
            if (revision < 0 || (path.empty() &&
                (!result["tess"].contains("bodies") || !result["tess"]["bodies"].is_array() ||
                 !result["tess"]["bodies"].empty()))) return;
            const int liveRevision = st.docMirror.docId() == docId ? st.docMirror.revision() : -1;
            if (revision < session->cachedRevision || revision < liveRevision) return;

            core::DocMirror fetched;
            std::string fetchedPath, error;
            if (!fetched.adoptActivateResponse(docId, result, fetchedPath, error)) return;
            const auto snapshot = fetched.snapshot();
            if (!snapshot.valid() || snapshot.revision != revision) return;
            auto& tab = st.docTabs[idx];
            const bool sameMesh = session->cachedRevision == revision &&
                session->cachedMirror.valid() && session->cachedAicmPath == path &&
                session->cachedDocMesh;
            session->cachedMirror = snapshot;
            session->cachedRevision = revision;
            session->cachedAicmPath = path;
            if (!sameMesh) {
                if (st.renderer) st.renderer->discardCachedMeshes(docId);
                session->cachedDocMesh = path.empty() ? std::make_shared<render::DocMesh>() : nullptr;
            }
            session->opsCatchupUncertain = false;
            tab.meshCacheInvalidated = !path.empty() && !sameMesh;

            // A may have been selected again before the obsolete completion arrived. Only
            // refresh that already-selected view while the exact binding is still unchanged.
            const bool refreshSelected = selected && st.isActiveMirrorDoc() &&
                st.docMirror.docId() == docId && st.docMirror.revision() == mirrorRevision &&
                st.docMirror.mutationGen() == mutation && revision > mirrorRevision;
            if (refreshSelected) {
                std::string activePath, activeError;
                const bool adopted = st.docMirror.adoptActivateResponse(docId, result, activePath, activeError);
                if (adopted) {
                    session->cachedMirror = st.docMirror.snapshot();
                    if (!activePath.empty()) {
                        st.loadDocMeshAsync(activePath, false, true, true);
                    } else {
                        st.unloadDocMesh();
                        if (st.renderer) st.renderer->setActiveMeshIdentity(docId, revision);
                    }
                    return;
                }
            }
            if (!sameMesh && !path.empty())
                st.cacheBackgroundDocMeshAsync(docId, revision, path);
        }, 120000);
}

void AppState::adoptCurrentOpsResponse(const core::OpsResponse& response, bool revisionChanged) {
    if (!response.ok || response.revision < 0 || response.revision != docMirror.revision()) return;
    if (revisionChanged) markHumanEdit(docMirror.docId(), response.revision);
    const int idx = tabIndexForActiveDoc();
    if (idx < 0) return;
    auto& tab = docTabs[idx];
    ensureTabSession(tab);
    const auto session = tab.session;
    if (!session || session->cachedRevision > response.revision) return;
    const auto snapshot = docMirror.snapshot();
    if (!snapshot.valid()) return;
    const bool sameRevision = session->cachedRevision == response.revision;
    const bool sameMesh = response.has_tess && sameRevision && session->cachedMirror.valid() &&
        session->cachedAicmPath == response.aicm_path && session->cachedDocMesh;
    session->cachedMirror = snapshot;
    session->cachedRevision = response.revision;
    if (!response.has_tess) {
        if (!sameRevision) {
            if (renderer) renderer->discardCachedMeshes(tab.docId);
            session->cachedAicmPath.clear();
            session->cachedDocMesh.reset();
            tab.meshCacheInvalidated = true;
            core::requireDocMesh(tab.docId, response.revision);
        }
        return;
    }
    if (session->opsCatchupPending || session->opsCatchupNeeded) {
        ++session->opsCatchupSerial;
        session->opsCatchupNeeded = false;
    }
    session->opsCatchupUncertain = false;
    session->cachedAicmPath = response.aicm_path;
    if (sameMesh) {
        tab.meshCacheInvalidated = false;
        return;
    }
    if (renderer) renderer->discardCachedMeshes(tab.docId);
    if (response.aicm_path.empty()) {
        session->cachedDocMesh = std::make_shared<render::DocMesh>();
        tab.meshCacheInvalidated = false;
        if (isActiveMirrorDoc()) {
            unloadDocMesh();
            if (renderer) renderer->setActiveMeshIdentity(tab.docId, response.revision);
            committedMeshDocId = tab.docId;
            committedMeshRevision = response.revision;
        }
        core::meshCatchupFinished(tab.docId, response.revision, true);
    } else {
        session->cachedDocMesh.reset();
        tab.meshCacheInvalidated = true;
        if (!isActiveMirrorDoc())
            cacheBackgroundDocMeshAsync(tab.docId, response.revision, response.aicm_path);
    }
}

void AppState::parkInactiveMirrorTree() {
    const int idx = tabIndexForActiveDoc();
    if (idx < 0 || idx == activeTab || docMirror.revision() < 0) return;
    auto& tab = docTabs[idx];
    ensureTabSession(tab);
    const auto session = tab.session;
    if (!session || session->cachedRevision >= docMirror.revision()) return;
    const auto snapshot = docMirror.snapshot();
    if (!snapshot.valid()) return;
    if (renderer) renderer->discardCachedMeshes(tab.docId);
    session->cachedMirror = snapshot;
    session->cachedRevision = snapshot.revision;
    session->cachedAicmPath.clear();
    session->cachedDocMesh.reset();
    tab.meshCacheInvalidated = true;
    catchUpSupersededOps(tab.docId, snapshot.revision);
}

void AppState::catchUpSupersededOps(const std::string& docId, int baseRevision) {
    const int idx = reresolveTabIndex(*this, -1, docId);
    if (idx < 0) return;
    auto& tab = docTabs[idx];
    ensureTabSession(tab);
    const auto session = tab.session;
    if (!session) return;
    ++session->opsCatchupSerial;
    session->opsCatchupNeeded = true;
    session->opsCatchupUncertain = true;
    tab.meshCacheInvalidated = true;
    core::requireDocMesh(docId, std::max(0, baseRevision));
    queueOpsCatchup(*this, docId, session);
}

void AppState::addDocTab(bool isAssembly) {
    if (!docMirror.hasDoc()) return;
    // Any deliberate open re-arms automatic reveals for this doc (the hand-close
    // suppression in openMirrorTab is a dismissal, not a permanent block).
    dismissedMirrorDocs.erase(docMirror.docId());
    // Multi-document: park the currently-active CAD tab's edit/display state before this new doc
    // becomes active, so switching BACK to it later restores its selection/mask/readouts (its PM /
    // sketch / measure already live on its own DocSession and survive regardless). Save its camera
    // too (mirrors the switchToTab leaving-camera capture).
    // The worker mirror already points at the new document, but the renderer still owns the leaving
    // tab's immutable buffers. Park them before the first upload for the new tab can replace them.
    if (renderer) renderer->parkActiveMeshes();
    noteLeavingTab(*this);
    if (DocSession* prev = activeSession()) {
        DocTab& cur = docTabs[activeTab];
        cur.yaw = yaw; cur.pitch = pitch; cur.zoom = zoom;
        cur.pan[0] = pan[0]; cur.pan[1] = pan[1]; cur.pan[2] = pan[2];
        cur.camValid = true;
        captureDocState(*prev);
    }
    DocTab t;
    t.kind = isAssembly ? DocTab::TabKind::Assembly : DocTab::TabKind::Part;
    t.docId = docMirror.docId();
    t.isAssembly = isAssembly;
    t.title = docTitle(docMirror.tree(), isAssembly);
    // A freshly created/opened doc's live camera becomes this tab's camera the first time the user
    // switches away. Until then it starts framed: zoom 1 / zero pan IS Zoom-to-Fit (ViewPreset::
    // ZoomFit) for whatever mesh lands, so the new doc never inherits the leaving tab's pan/zoom
    // (which aims at a spot on a different part). Orientation carries over, as ZoomFit keeps it.
    animActive = false;
    zoom = 1.0f;
    pan[0] = pan[1] = pan[2] = 0.0f;
    docTabs.push_back(std::move(t));
    activeTab = (int)docTabs.size() - 1;
    // Give the new tab its own editing/display session and point the active-subsystem borrows at it.
    ensureTabSession(docTabs[activeTab]);
    reseatActiveSubsystems(docTabs[activeTab].session.get());
}

// Persisted display quality -> every open part/assembly doc. The engine defaults a new doc to
// "fine"; Settings::displayQuality survives restarts but was only ever pushed when the user
// clicked the control, so a saved Draft/Standard rendered at Fine after relaunch (and in docs
// opened later). Each tab remembers the tier it was last pushed; a differing tab is re-tiered once.
void AppState::syncDisplayQuality() {
    if (!workerStarted || workerBootPending) return;
    for (auto& tab : docTabs) {
        if (tab.docId.empty() || tab.displayQualityApplied == settings.displayQuality) continue;
        if (tab.kind != DocTab::TabKind::Part && tab.kind != DocTab::TabKind::Assembly) continue;
        // Mark first so there is exactly one request per change; a failure is logged, not retried.
        tab.displayQualityApplied = settings.displayQuality;
        const std::string docId = tab.docId;
        rpc.call("doc_set_display_quality",
                 nlohmann::json{{"doc_id", docId}, {"origin", "system"},
                                {"quality", settings.displayQuality}},
                 [this, docId](const core::RpcResult& r) {
                     if (!r.ok) {
                         addLog("[err] display quality: " + r.err);
                         return;
                     }
                     if (!r.result.is_object() || r.result.contains("code")) return;
                     const int revision = r.result.value("revision", -1);
                     bool open = false;
                     for (const auto& t : docTabs)
                         if (t.docId == docId) { open = true; break; }
                     if (!open || revision < 0) return;
                     if (!isActiveMirrorDoc() || docMirror.docId() != docId) {
                         core::requireDocMesh(docId, revision);
                         return;
                     }
                     if (revision != docMirror.revision()) {
                         if (revision > docMirror.revision())
                             core::requireDocMesh(docId, revision);
                         return;
                     }
                     if (!r.result.contains("tess") || !r.result["tess"].is_object() ||
                         r.result["tess"].contains("mesh_error") ||
                         !r.result["tess"].contains("aicm_path")) {
                         core::requireDocMesh(docId, docMirror.revision());
                         return;
                     }
                     const std::string aicm = r.result["tess"].value("aicm_path", std::string());
                     if (!aicm.empty()) loadDocMeshAsync(aicm);
                 },
                 /*timeoutMs=*/120000);
    }
}

// Multi-document: park the active CAD tab's per-doc VALUE state into its DocSession before a switch.
// This REPLACES the old "cancel the in-progress edit" behavior — a switch now PRESERVES the open PM
// form / active sketch / measurement (those live on the session's own PropertyManager / SketchMode /
// EvaluateDialogs and survive untouched; only the AppState value fields are parked here). No-op on a
// non-CAD tab (Drawing / Schematic / PCB have no DocSession).
static void parkActiveCadSession(AppState& st) {
    if (DocSession* s = st.activeSession()) st.captureDocState(*s);
}

// Open an already-created worker ECAD doc as a new Schematic/PCB tab and make it active. Callers
// append the tab BEFORE feeding the RPC response into ecad_panel so its per-document state resolver
// targets this tab rather than the previously-active document. The Drawing-tab discipline applies:
// no DocMirror touch. The leaving CAD tab's edit/display state is PARKED (not cancelled) so the part
// behind the ECAD canvas keeps its in-progress PM form / sketch / measure.
void AppState::addEcadTab(const std::string& kind, const std::string& ecadDocId_,
                          int ecadRevision_, const std::string& title) {
    if (ecadDocId_.empty()) return;
    noteLeavingTab(*this);
    parkActiveCadSession(*this);
    // Save the leaving 3D tab's camera (mirrors switchToTab step 2; skipped for drawing/ECAD tabs).
    if (activeTab >= 0 && activeTab < (int)docTabs.size() &&
        docTabs[activeTab].kind != DocTab::TabKind::Drawing &&
        docTabs[activeTab].kind != DocTab::TabKind::Schematic &&
        docTabs[activeTab].kind != DocTab::TabKind::PCB) {
        DocTab& cur = docTabs[activeTab];
        cur.yaw = yaw; cur.pitch = pitch; cur.zoom = zoom;
        cur.pan[0] = pan[0]; cur.pan[1] = pan[1]; cur.pan[2] = pan[2];
        cur.camValid = true;
    }

    DocTab t;
    t.kind = (kind == "pcb") ? DocTab::TabKind::PCB : DocTab::TabKind::Schematic;
    t.ecadDocId = ecadDocId_;
    t.ecadRevision = ecadRevision_;
    t.title = title.empty() ? (kind == "pcb" ? std::string("PCB1") : std::string("Schematic1"))
                            : title;
    docTabs.push_back(std::move(t));
    activeTab = (int)docTabs.size() - 1;
    activeWorkspace = Workspace::Electronics;
    // Keep the AppState reflection in step (app.cpp ECAD helpers read st.ecadDocId/ecadRevision).
    ecadDocId = ecadDocId_;
    ecadRevision = ecadRevision_;
    ecadSimResults = nlohmann::json();
    ecadSimAnalysis = 0;
    animActive = false;
    showRibbon = true;
    ribbonTab = docTabs[activeTab].kind == DocTab::TabKind::Schematic
                    ? RT_Schematic
                    : RT_PCB;
    wantFocusEcad = 6;
    // An ECAD tab does not use the CAD subsystems — point st.propertyManager / sketchMode /
    // evaluateDialogs back at the fallback singletons so nothing acts on the parked part behind it.
    reseatActiveSubsystems(nullptr);
    addLog("[tabs] new ECAD " + kind + " tab '" + docTabs[activeTab].title + "' (" + ecadDocId_ + ")");
}

void AppState::syncEcadProjectFiles(const std::string& project) {
    if (project.empty()) return;
    std::string sch, pcb;
    for (const auto& tab : docTabs) {
        if (tab.ecadProjectPath != project) continue;
        if (tab.kind == DocTab::TabKind::Schematic && !tab.path.empty()) sch = tab.path;
        if (tab.kind == DocTab::TabKind::PCB && !tab.path.empty()) pcb = tab.path;
    }
    for (const auto& tab : docTabs) {
        if (tab.ecadProjectPath != project) continue;
        if (sch.empty()) sch = tab.ecadProjectSchPath;
        if (pcb.empty()) pcb = tab.ecadProjectPcbPath;
    }
    for (auto& tab : docTabs) {
        if (tab.ecadProjectPath != project) continue;
        tab.ecadProjectSchPath = sch;
        tab.ecadProjectPcbPath = pcb;
    }
}

// Switch the active document to docTabs[idx].
//
// NO TAB IS EVER AUTO-CLOSED HERE. Until 2026-08-06 this wrapper swept the tab the user was
// LEAVING when it was an AI mirror the agent had "finished" (agentDone) and never written to
// (lastAgentEditAt still default) — meant to clear away a shell the agent opened and ignored.
// It did the opposite: `agentDone` is set by doc.closed(last_writer_detached), which hostd
// emits at the END OF EVERY TURN (the general lane spawns a fresh worker per turn), so a part
// the agent had just minted and not yet built into matched the sweep within seconds of being
// created. Glancing at another tab then detached the GUI's only view of it, and because
// detach_doc on a read-only attach reports no surviving-close note, the part vanished from the
// tab strip AND from Artifacts ▸ Agent Documents — unreachable until the agent's first
// add_features pushed a doc.changed that re-revealed the mirror. That is exactly the reported
// "I can't open the new part until the AI adds the first feature to it" (reproduced against an
// isolated hostd: mint an empty agent doc, switch away, tab gone; apply one feature, tab back).
// A tab now closes only when the user closes it, when the daemon really closes the doc, or
// when a reconnect proves it gone.
void AppState::switchToTab(int idx) {
    if (idx < 0 || idx >= (int)docTabs.size()) return;
    const auto switchStarted = std::chrono::steady_clock::now();
    const bool cacheInvalidated = docTabs[idx].meshCacheInvalidated;
    docTabs[idx].aiPulse = false;   // the user is now looking at it — stop the AI-activity glow
    docTabs[idx].activationHeldByBrake = false;  // any switch (incl. manual) resolves the mark
    // Already-active no-op early-out (part/asm: also require the mirror to match; drawing/ECAD: by
    // index, since they don't drive the DocMirror — their id lives in a separate worker registry).
    if (idx == activeTab) {
        if (docTabs[idx].kind == DocTab::TabKind::Drawing ||
            docTabs[idx].kind == DocTab::TabKind::Schematic ||
            docTabs[idx].kind == DocTab::TabKind::PCB) return;
        if (docMirror.docId() == docTabs[idx].docId) return;
    }

    noteLeavingTab(*this);
    if (asmPanels) asmPanels->closeAllToolForms(*this);
    // 1) Park the LEAVING CAD tab's per-doc value state into its session (its PM form / sketch /
    //    measure live on the session and are preserved — switching no longer cancels them).
    parkActiveCadSession(*this);

    // 2) Save the LEAVING tab's camera so it keeps its own view (only meaningful for a 3D part/asm
    //    tab — a Drawing tab's "camera" is its sheet pan/zoom, and an ECAD tab's is its 2D canvas
    //    pan/zoom, both persisted live in their own state; the 3D camera doesn't apply to either).
    if (activeTab >= 0 && activeTab < (int)docTabs.size() &&
        docTabs[activeTab].kind != DocTab::TabKind::Drawing &&
        docTabs[activeTab].kind != DocTab::TabKind::Schematic &&
        docTabs[activeTab].kind != DocTab::TabKind::PCB) {
        DocTab& cur = docTabs[activeTab];
        cur.yaw = yaw; cur.pitch = pitch; cur.zoom = zoom;
        cur.pan[0] = pan[0]; cur.pan[1] = pan[1]; cur.pan[2] = pan[2];
        cur.camValid = true;
    }

    DocTab& dst0 = docTabs[idx];

    // 2b) DRAWING tab: do NOT touch the DocMirror (a drawing id is not a doc_* session). The active
    //     part/asm stays loaded behind the sheet; the central area branches to the 2D renderer on
    //     activeTabIsDrawing(). Re-fetch drawing_get on activation so source-part edits reflect.
    if (dst0.kind == DocTab::TabKind::Drawing) {
        activeTab = idx;
        activeWorkspace = Workspace::Drawing;   // the sheet renders in the Drawing workspace
        animActive = false;
        reseatActiveSubsystems(nullptr);   // drawing tab: CAD subsystems fall back to the singletons
        // A drawing has no Assembly/ECAD context; otherwise it keeps whatever ribbon was forward.
        if (ribbonTab == RT_Assembly || ribbonTab == RT_PCB ||
            ribbonTab == RT_Schematic)
            ribbonTab = RT_Features;
        fetchDrawingTabAsync(dst0.drawingDocId);
        addLog("[tabs] switched to drawing '" + dst0.title + "' (" + dst0.drawingDocId + ")");
        return;
    }

    // 2c) SCHEMATIC / PCB tab: like a Drawing, do NOT touch the DocMirror — an ECAD id lives in the
    //     worker's separate ecad_* registry, and the central area shows the ECAD editor canvas (the
    //     active part/asm stays loaded behind it). Point the editor at this tab's doc + revision and
    //     refresh its mirror (ecad_tree) so the canvas reflects any out-of-band edits, then surface
    //     the ECAD dock with the document-kind ribbon forward. activeTab is set BEFORE the mirror
    //     ecad_panel state() resolver targets this tab's per-document EcadEditorState.
    if (dst0.kind == DocTab::TabKind::Schematic || dst0.kind == DocTab::TabKind::PCB) {
        activeTab = idx;
        activeWorkspace = Workspace::Electronics;   // the ECAD canvas only renders on this workspace
        animActive = false;
        reseatActiveSubsystems(nullptr);  // ECAD tab: CAD subsystems fall back to the singletons
        ecadDocId   = dst0.ecadDocId;     // mirror the active ECAD doc onto AppState (app.cpp helpers)
        ecadRevision = dst0.ecadRevision;
        ecadSimResults = dst0.ecadSimResults;
        ecadSimAnalysis = dst0.ecadSimAnalysis;
        if (!ecadDocId.empty()) {
            ui::ecadEditorMirror().setDocId(ecadDocId);
            const std::string id = ecadDocId;
            rpc.call("ecad_tree", {{"doc_id", id}}, [this, id](const core::RpcResult& r) {
                if (!r.ok || !r.result.is_object() || r.result.contains("code")) {
                    if (!r.err.empty())
                        addLog("[tabs] ecad_tree on switch failed for " + id + ": " + r.err);
                    return;
                }
                for (auto& tab : docTabs) {
                    if (tab.ecadDocId != id) continue;
                    const int revision = r.result.value("revision", -1);
                    if (revision >= 0 && revision < tab.ecadRevision) return;
                    if (revision >= 0) tab.ecadRevision = revision;
                    tab.ecadSessionDirty = r.result.value("dirty", tab.ecadSessionDirty);
                    tab.ecadFileChanged = r.result.value("file_changed", false);
                    tab.ecadKicadLocked = r.result.value("kicad_locked", false);
                    ui::ecadSetFileState(id, tab.path, tab.dirty || tab.ecadSessionDirty,
                                         tab.ecadFileChanged, tab.ecadKicadLocked);
                    if (activeTab >= 0 && activeTab < (int)docTabs.size() &&
                        docTabs[activeTab].ecadDocId == id) {
                        ecadRevision = tab.ecadRevision;
                        ui::ecadEditorLoadResponse(r.result);
                    }
                    break;
                }
            });
        }
        showRibbon = true;
        ribbonTab = dst0.kind == DocTab::TabKind::Schematic ? RT_Schematic : RT_PCB;
        wantFocusEcad = 6;                 // surface the ECAD editor dock (focus settles over frames)
        addLog("[tabs] switched to ECAD '" + dst0.title + "' (" + dst0.ecadDocId + ")");
        return;
    }

    DocTab& dst = docTabs[idx];
    ensureTabSession(dst);   // a never-activated tab gets its session on first switch-in

    // 2d) Destination camera, before ANY bind path below (gpu-cache, cached-async, pushed-async,
    //     doc_activate): the async paths return early, and a camera applied only on the gpu-cache
    //     path left a mirror tab bound from its parked snapshot looking through the leaving tab's
    //     pan/zoom. A never-viewed tab (an agent-minted mirror) starts framed: zoom 1 / zero pan is
    //     Zoom-to-Fit for whatever mesh lands, and it keeps fitting while the agent grows the part.
    animActive = false;  // cancel any in-flight tween from the leaving doc
    if (dst.camValid) {
        yaw = dst.yaw; pitch = dst.pitch; zoom = dst.zoom;
        pan[0] = dst.pan[0]; pan[1] = dst.pan[1]; pan[2] = dst.pan[2];
    } else {
        zoom = 1.0f;
        pan[0] = pan[1] = pan[2] = 0.0f;
    }

    // 3) Pure host-side bind for an unchanged already-open document. No WorkerClient call is made:
    //    its global call mutex is intentionally bypassed, so an agent job on another document cannot
    //    stall the UI. A pushed foreign revision binds only after its background prewarm completes.
    std::string aicmPath, err;
    bool useLocalCache = false;
    const bool awaitingPushedMesh =
        cacheInvalidated && !dst.session->opsCatchupUncertain &&
        dst.session->cachedRevision >= 0 &&
        dst.session->cachedMirror.valid() &&
        dst.session->cachedMirror.docId == dst.docId &&
        dst.session->cachedMirror.revision == dst.session->cachedRevision &&
        !dst.session->cachedAicmPath.empty();
    if (cacheInvalidated && !awaitingPushedMesh) {
        if (renderer) renderer->discardCachedMeshes(dst.docId);
        dst.session->cachedAicmPath.clear();
        dst.session->cachedRevision = -1;
        dst.session->cachedMirror = {};
        dst.session->cachedDocMesh.reset();
    } else if (!cacheInvalidated) {
        // Warm GPU/CPU mesh: full O(1) bind path.
        useLocalCache = dst.session->cachedRevision >= 0 &&
                        dst.session->cachedMirror.valid() &&
                        dst.session->cachedMirror.docId == dst.docId &&
                        dst.session->cachedMirror.revision == dst.session->cachedRevision &&
                        dst.session->cachedDocMesh;
        if (useLocalCache) aicmPath = dst.session->cachedAicmPath;
        // Snapshot+AICM path valid but GPU/CPU mesh not parked (evicted or never committed):
        // restore the mirror and async-load the mesh — no doc_activate RPC needed.
        if (!useLocalCache &&
            dst.session->cachedRevision >= 0 &&
            dst.session->cachedMirror.valid() &&
            dst.session->cachedMirror.docId == dst.docId &&
            dst.session->cachedMirror.revision == dst.session->cachedRevision &&
            !dst.session->cachedAicmPath.empty()) {
            if (renderer) renderer->parkActiveMeshes();
            activeTab = idx;
            if (activeWorkspace != Workspace::Model && activeWorkspace != Workspace::Simulate &&
                activeWorkspace != Workspace::Manufacture)
                activeWorkspace = Workspace::Model;
            reseatActiveSubsystems(dst.session.get());
            restoreDocState(*dst.session);
            docMirror.restoreSnapshot(dst.session->cachedMirror);
            dst.isAssembly = docMirror.tree().is_object() &&
                             (jtab(docMirror.tree(), "schema") == "aicad.asm/1");
            dst.title = docTitle(docMirror.tree(), dst.isAssembly);
            ui::featureTreeResetTransient();
            zoomToBBoxRequested = false;
            unloadDocMesh();
            selection.mutableItems() = std::move(dst.session->selItems);
            dst.session->selItems.clear();
            hover = dst.session->hover;
            pickStatus = std::move(dst.session->pickStatus);
            loadDocMeshAsync(dst.session->cachedAicmPath, false, true, true);
            const double shellMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - switchStarted).count();
            addLog("[perf] tab_switch doc=" + dst.docId +
                       " path=cached-async shell=" + std::to_string(shellMs) + "ms");
            return;
        }
    }
    const bool ok = useLocalCache;
    if (awaitingPushedMesh) {
        // The push arrived before its background prewarm finished. Bind its tree immediately and
        // promote the same AICM path to a visible async load — never serialize behind doc_rebuild.
        if (renderer) renderer->parkActiveMeshes();
        activeTab = idx;
        if (activeWorkspace != Workspace::Model && activeWorkspace != Workspace::Simulate &&
            activeWorkspace != Workspace::Manufacture)
            activeWorkspace = Workspace::Model;
        reseatActiveSubsystems(dst.session.get());
        restoreDocState(*dst.session);
        docMirror.restoreSnapshot(dst.session->cachedMirror);
        dst.isAssembly = docMirror.tree().is_object() &&
                         (jtab(docMirror.tree(), "schema") == "aicad.asm/1");
        dst.title = docTitle(docMirror.tree(), dst.isAssembly);
        ui::featureTreeResetTransient();
        zoomToBBoxRequested = false;
        unloadDocMesh();
        selection.mutableItems() = std::move(dst.session->selItems);
        dst.session->selItems.clear();
        hover = dst.session->hover;
        pickStatus = std::move(dst.session->pickStatus);
        loadDocMeshAsync(dst.session->cachedAicmPath, false, true, true);
        const double shellMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - switchStarted).count();
        addLog("[perf] tab_switch doc=" + dst.docId +
                   " path=pushed-async shell=" + std::to_string(shellMs) + "ms");
        return;
    }
    if (!ok) {
        // Async activation path: finish the tab UI shell now, apply tree/mesh when the call
        // drains. doc_activate serves the daemon's warm read-cache compile (no recompile /
        // re-tess when the doc is unchanged — the shared-daemon AI-audit case); it falls back
        // to the full forced rebuild inside the engine only when that cache is cold.
        const std::string rebuildDocId = dst.docId;
        const int rebuildTabIdx = idx;
        // A mirror of a doc ANOTHER client owns must never reach doc_activate while it has
        // an alternative: doc_activate takes that doc's per-doc engine mutex, so clicking the
        // tab for the part an agent is mid-burst on blocked for 142.9 s on a live run. Ask the
        // daemon for its last pushed revision instead — registry-only, no engine call. If it
        // has one, the retry below lands on the pushed/cached fast path and never activates.
        const bool spectating = dst.aiHandoff && !dst.userAdopted;
        if (spectating && !snapshotPrimeInFlight.count(rebuildDocId)) {
            snapshotPrimeInFlight.insert(rebuildDocId);
            core::primeMirrorFromSnapshot(*this, rebuildDocId, [this, rebuildDocId](bool got) {
                snapshotPrimeInFlight.erase(rebuildDocId);
                if (!got) return;   // nothing parked — the doc_activate below still runs
                const int i = reresolveTabIndex(*this, -1, rebuildDocId);
                if (i >= 0 && i == activeTab) switchToTab(i);
            });
        }
        if (loadingToastInFlight.insert(rebuildDocId).second)   // dedup: one toast per rebuild
            toast(ui::ToastLevel::Info, "Loading " + dst.title + "…");
        // Select the shell immediately but never show another document's stale geometry under it.
        // Park the leaving doc's active GPU buffers first so its own next bind stays O(1).
        if (renderer) renderer->parkActiveMeshes();
        activeTab = idx;
        if (activeWorkspace != Workspace::Model && activeWorkspace != Workspace::Simulate &&
            activeWorkspace != Workspace::Manufacture)
            activeWorkspace = Workspace::Model;
        reseatActiveSubsystems(dst.session.get());
        restoreDocState(*dst.session);
        ui::featureTreeResetTransient();
        zoomToBBoxRequested = false;
        unloadDocMesh();
        // The strip shows this tab from now on, but the mirror still holds the leaving doc until
        // the activation drains: hold the selection against ensureActiveTab's per-frame
        // mirror reconcile, or it snaps back to the previous part one frame after the click.
        switchHold.begin(rebuildDocId, docMirror.docId());
        // Activation coalescing: bump the generation for every switch that needs an async
        // doc_activate. While one is already in flight, don't queue a second RPC — overwrite
        // the pending slot so N rapid switches during that one in-flight call collapse to a
        // single follow-up activation for the FINAL tab (at most 2 engine activations total,
        // never N). The in-flight completion callback drains the pending slot (see
        // activateTabDocAsync below).
        const uint64_t gen = ++activationGeneration;
        if (activationInFlight) {
            pendingActivateTab = rebuildTabIdx;
            pendingActivateDocId = rebuildDocId;
            pendingActivateGeneration = gen;
            const double shellMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - switchStarted).count();
            addLog("[perf] tab_switch doc=" + rebuildDocId +
                       " path=async-rebuild-coalesced gen=" + std::to_string(gen) +
                       " shell=" + std::to_string(shellMs) + "ms");
            return;
        }
        activationInFlight = true;
        ++rebuildsInFlight;
        const auto rebuildQueuedAt = std::chrono::steady_clock::now();
        const double shellMs = std::chrono::duration<double, std::milli>(
            rebuildQueuedAt - switchStarted).count();
        addLog("[perf] tab_switch doc=" + rebuildDocId +
                   " path=async-rebuild gen=" + std::to_string(gen) +
                   " shell=" + std::to_string(shellMs) + "ms");
        activateTabDocAsync(rebuildDocId, rebuildTabIdx, gen, rebuildQueuedAt);
        return;
    }

    activeTab = idx;
    // A Part/Assembly renders in the 3D viewport, which is hosted by the Model / Simulate / Manufacture
    // workspaces. Only pull to Model when the current workspace CAN'T host a 3D part (Electronics, PLM,
    // Parts Library, AI, Reverse Eng) — so switching among parts inside Simulate/Manufacture doesn't
    // yank the user back to Model.
    if (activeWorkspace != Workspace::Model && activeWorkspace != Workspace::Simulate &&
        activeWorkspace != Workspace::Manufacture)
        activeWorkspace = Workspace::Model;
    // Re-seat the active PM / sketch / evaluate borrows at THIS document's session, then restore its
    // parked MODEL state (hidden-body mask + readouts + tree highlight) BEFORE loadDocMesh so the
    // mask is preserved across the rebuild. The viewport selection is restored AFTER the mesh load
    // (loadDocMesh clears the live selection).
    reseatActiveSubsystems(dst.session.get());
    // Result colormap/legend is GLOBAL viewport state — tear it down so the leaving doc's stress
    // overlay never paints the entering doc's mesh. FEA results are transient (re-run to see them),
    // so nothing persisted is lost. The entering doc's SimManager re-pulls its studies on first draw.
    if (simManager) simManager->clearResultOverlay(*this);
    restoreDocState(*dst.session);
    // Feature-tree file-static transients (in-progress inline rename, multi-select, the panel's
    // current save path) are NOT yet per-document; clear them on every switch exactly as the old
    // clearViewportForNewDoc path did, so doc A's rename buffer / save path can't bleed onto doc B.
    // The one-shot zoom-to-bbox request is likewise dropped (it is transient, not per-doc state).
    ui::featureTreeResetTransient();
    zoomToBBoxRequested = false;

    const auto meshBindStarted = std::chrono::steady_clock::now();
    std::string bindErr;
    if (!bindCachedDocMesh(*dst.session, bindErr)) {
        unloadDocMesh();
        addLog("[tabs] local cache bind failed for " + dst.docId + ": " + bindErr);
        toast(ui::ToastLevel::Error, "Couldn't switch document: " + bindErr);
        return;
    }
    const double meshBindMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - meshBindStarted).count();

    dst.isAssembly = docMirror.tree().is_object() &&
                     (jtab(docMirror.tree(), "schema") == "aicad.asm/1");
    dst.title = docTitle(docMirror.tree(), dst.isAssembly);

    // 5b) Restore the viewport selection now that the mesh is loaded (loadDocMesh cleared it). Assign
    //     items directly so the resolved selectors survive and the observer isn't re-fired (the picks
    //     were already resolved when first made on this doc).
    selection.mutableItems() = std::move(dst.session->selItems);
    dst.session->selItems.clear();
    hover = dst.session->hover;
    pickStatus = std::move(dst.session->pickStatus);

    // 7) Contextual ribbon (Wave 2 2D): Assembly docs want the Assembly tab forward (mirrors New
    //    Assembly). A Part has no Assembly/PCB context, so coming from either (e.g. switching from a
    //    Schematic/PCB tab, or an assembly) snaps the ribbon back to Features.
    if (dst.isAssembly) { showRibbon = true; ribbonTab = RT_Assembly; }
    else if (ribbonTab == RT_Assembly || ribbonTab == RT_PCB ||
             ribbonTab == RT_Schematic) ribbonTab = RT_Features;

    // SimManager is per-document and retains its known studies. Do not synchronously refresh here:
    // even a read-only RPC shares the worker queue with agent jobs and used to turn a GPU-cache bind
    // into a multi-second wait. The simulation panel refreshes when it is actually drawn.
    if (!dst.isAssembly && simManager && simManager->studyCount() > 0) {
        showSimulationTools = true;
        ribbonTab = RT_Simulation;
        leftPaneTab = LP_Simulation;
    }

    addLog("[tabs] switched to '" + dst.title + "' (doc " + dst.docId +
           ", rev " + std::to_string(docMirror.revision()) + ")");
    const double totalMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - switchStarted).count();
    addLog("[perf] tab_switch doc=" + dst.docId + " path=gpu-cache mesh=" +
                       std::to_string(meshBindMs) + "ms total=" + std::to_string(totalMs) + "ms");
}

void AppState::activateTabDocAsync(const std::string& docId, int tabIdx, uint64_t generation,
                                   std::chrono::steady_clock::time_point queuedAt) {
    // doc_activate serves the engine's warm read-cache compile (no recompile / re-tess when
    // the doc is unchanged); a stale hostd that predates the method is handled below this
    // layer — engine::call falls back to the forced doc_rebuild on "unknown method".
    rpc.call("doc_activate", nlohmann::json{{"doc_id", docId}, {"origin", "system"}},
             [this, docId, tabIdx, generation, queuedAt](const core::RpcResult& r) {
                 activationInFlight = false;
                 --rebuildsInFlight;
                 // Activation coalescing: this was the one in-flight doc_activate. If newer
                 // switches queued behind it while it ran, dispatch the LATEST pending tab now
                 // (never every intermediate one) — the "N rapid switches -> at most 2 engine
                 // activations" guarantee. Runs unconditionally, before any early return below,
                 // so a closed/errored tab never strands a coalesced switch.
                 if (pendingActivateTab >= 0) {
                     const int nextIdxRaw = pendingActivateTab;
                     const std::string nextDocId = pendingActivateDocId;
                     const uint64_t nextGen = pendingActivateGeneration;
                     pendingActivateTab = -1;
                     pendingActivateDocId.clear();
                     // nextIdxRaw was captured when THIS switch coalesced behind the in-flight
                     // call; re-resolve by docId in case a tab close since then shifted indices
                     // (see reresolveTabIndex above).
                     const int nextIdx = reresolveTabIndex(*this, nextIdxRaw, nextDocId);
                     if (nextIdx < 0) {
                         addLog("[tabs] coalesced async activation for " + nextDocId +
                                " dropped — tab closed/changed");
                     } else {
                         activationInFlight = true;
                         ++rebuildsInFlight;
                         activateTabDocAsync(nextDocId, nextIdx, nextGen,
                                              std::chrono::steady_clock::now());
                     }
                 }
                 const double rebuildMs = std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - queuedAt).count();
                 addLog("[perf] tab_switch_rebuild doc=" + docId +
                                  " gen=" + std::to_string(generation) +
                                  " total=" + std::to_string(rebuildMs) + "ms");
                 loadingToastInFlight.erase(docId);
                 // tabIdx was captured at dispatch time; re-resolve by docId (see
                 // reresolveTabIndex above) instead of trusting it directly — a closeDocTab for
                 // an EARLIER tab (switchToTab's empty-mirror sweep, a real doc.closed for a
                 // different background mirror, or a user close) can have shifted this tab's real
                 // index down since the RPC was sent.
                 const int idx = reresolveTabIndex(*this, tabIdx, docId);
                 if (idx < 0) {
                     addLog("[tabs] async activation for " + docId +
                            " ignored — tab closed/changed");
                     return;
                 }
                 if (activeTab != idx) {
                     // User switched away — still update that tab's session cache when possible.
                     addLog("[tabs] async activation for " + docId + " completed off-screen");
                 }
                 std::string aicm, e2;
                 // Only adopt into the live mirror if this tab is still active AND this is
                 // still the newest activation for it. `generation` was previously logged but
                 // never compared: a doc_activate that queued 142.9 s behind an agent's write
                 // burst came back holding a two-minute-old tree + AICM, and adopting that
                 // would have replaced the live pushed revision the mirror had caught up to
                 // in the meantime. Superseded results still park below (the `else` branch),
                 // where a stale revision is harmless.
                 const bool current = generation == activationGeneration;
                 // The newest activation for this doc ended: release the strip's hold. A
                 // success adopts below within this same drain; a failure lets the next
                 // ensureActiveTab return the selection to the doc the mirror still holds.
                 if (current) switchHold.end(docId);
                 if (!r.ok) {
                     toast(ui::ToastLevel::Error, "Couldn't switch document: " + r.err);
                     return;
                 }
                 if (!current)
                     addLog("[tabs] async activation for " + docId + " superseded (gen " +
                            std::to_string(generation) + " < " +
                            std::to_string(activationGeneration) + ") — not adopted");
                 // A push can advance the live mirror or its parked cache while this
                 // activation is in flight. Generation tracks switches, not revisions.
                 const long returnedRevision = r.result.value("revision", -1L);
                 const bool meshAvailable = r.result.contains("tess") &&
                     r.result["tess"].is_object() &&
                     !r.result["tess"].contains("mesh_error") &&
                     r.result["tess"].contains("aicm_path") &&
                     r.result["tess"]["aicm_path"].is_string() &&
                     (!r.result["tess"]["aicm_path"].get<std::string>().empty() ||
                      (r.result["tess"].contains("bodies") &&
                       r.result["tess"]["bodies"].is_array() &&
                       r.result["tess"]["bodies"].empty()));
                 const long liveRevision = docMirror.docId() == docId ? docMirror.revision() : -1;
                 const long cachedRevision = docTabs[idx].session
                     ? docTabs[idx].session->cachedRevision : -1;
                 if (returnedRevision < std::max(liveRevision, cachedRevision)) {
                     addLog("[tabs] stale activation ignored for " + docId);
                     return;
                 }
                 if (activeTab == idx && current) {
                     if (!docMirror.adoptActivateResponse(docId, r.result, aicm, e2)) {
                         toast(ui::ToastLevel::Error, "Couldn't switch document: " + e2);
                         return;
                     }
                     DocTab& d = docTabs[idx];
                     d.isAssembly = docMirror.tree().is_object() &&
                                    (jtab(docMirror.tree(), "schema") == "aicad.asm/1");
                     d.title = docTitle(docMirror.tree(), d.isAssembly);
                    if (!aicm.empty()) {
                        // Both platforms: loadAicmFile can be multi-100ms (disk parse on
                        // desktop; emscripten_fetch+parse on web). This callback runs on the
                        // GL/main thread during rpc.drain() — never block it. Route through
                        // the async loader (loader pthread); drainMeshLoads() commits + fills
                        // cachedDocMesh next frame. meshGen_ latest-wins drops stale
                        // completions if the user switches again mid-load.
                        loadDocMeshAsync(aicm, false, true, true);
                     } else if (meshAvailable) {
                         unloadDocMesh();
                         if (renderer) renderer->setActiveMeshIdentity(docId, docMirror.revision());
                         committedMeshDocId = docId;
                         committedMeshRevision = docMirror.revision();
                         d.session->cachedDocMesh = std::make_shared<render::DocMesh>();
                         core::meshCatchupFinished(docId, docMirror.revision(), true);
                     } else {
                         core::requireDocMesh(docId, docMirror.revision());
                     }
                     // Park snapshot + path now so a mid-load switch-away/back can take the
                     // cached-async path (no second doc_activate) while the mesh still loads.
                     d.session->cachedMirror = docMirror.snapshot();
                     d.session->cachedAicmPath = aicm;
                     d.session->cachedRevision = docMirror.revision();
                     d.meshCacheInvalidated = !meshAvailable || !aicm.empty();
                     selection.mutableItems() = std::move(d.session->selItems);
                     d.session->selItems.clear();
                     hover = d.session->hover;
                     pickStatus = std::move(d.session->pickStatus);
                     if (d.isAssembly) { showRibbon = true; ribbonTab = RT_Assembly; }
                     else if (ribbonTab == RT_Assembly || ribbonTab == RT_PCB ||
                              ribbonTab == RT_Schematic)
                         ribbonTab = RT_Features;
                 } else {
                    // Park mesh path on the session so the next switch can use the fast path.
                    // Never let an OLDER revision overwrite what the tab already has: this
                    // branch also catches the superseded case above, and a doc_activate that
                    // spent two minutes queued behind a writer comes back older than the
                    // pushed revisions the tab prewarmed while it waited.
                    core::DocMirror fetched;
                    std::string aicmPark, parkError;
                    if (docTabs[idx].session &&
                        fetched.adoptActivateResponse(docId, r.result, aicmPark, parkError)) {
                        auto& session = *docTabs[idx].session;
                        session.cachedMirror = fetched.snapshot();
                        session.cachedRevision = fetched.revision();
                        session.cachedAicmPath = aicmPark;
                        if (!meshAvailable) {
                            docTabs[idx].meshCacheInvalidated = true;
                            core::requireDocMesh(docId, fetched.revision());
                        } else if (!aicmPark.empty()) {
                            docTabs[idx].meshCacheInvalidated = true;
                            cacheBackgroundDocMeshAsync(docId, fetched.revision(), aicmPark);
                        } else {
                            session.cachedDocMesh = std::make_shared<render::DocMesh>();
                            docTabs[idx].meshCacheInvalidated = false;
                            core::meshCatchupFinished(docId, fetched.revision(), true);
                        }
                    }
                 }
             }, 120000);
}

void AppState::closeDocTab(int idx, bool detachOnly, bool engineClosed) {
    if (idx < 0 || idx >= (int)docTabs.size()) return;
    const auto& closingTab = docTabs[idx];
    const std::string pendingId = closingTab.kind == DocTab::TabKind::Drawing
        ? closingTab.drawingDocId
        : (closingTab.kind == DocTab::TabKind::Schematic || closingTab.kind == DocTab::TabKind::PCB)
            ? closingTab.ecadDocId : closingTab.docId;
    if (!pendingId.empty() && hasPendingHumanMutations(pendingId)) {
        toast(ui::ToastLevel::Info, "Wait for the current edit to finish before closing.");
        return;
    }
    if (docTabs[idx].kind == DocTab::TabKind::Part ||
        docTabs[idx].kind == DocTab::TabKind::Assembly) {
        const std::string docId = docTabs[idx].docId;
        for (const auto& drawing : docTabs) {
            if (drawing.kind == DocTab::TabKind::Drawing && drawing.sourceDocId == docId &&
                drawing.path.empty() &&
                (drawing.dirty || hasPendingHumanMutations(drawing.drawingDocId))) {
                toast(ui::ToastLevel::Warn, "Save or close this part's unsaved drawings first.");
                return;
            }
        }
        const auto session = docTabs[idx].session;
        // Even discard/detach must finish accepted edits before dropping the engine document.
        // A failed edit still permits an explicitly requested close; its callback reports it.
        if (session && session->sim) session->sim->flushPendingEdits(*this, docId);
        const auto tab = std::find_if(docTabs.begin(), docTabs.end(),
                                     [&](const DocTab& t) { return t.docId == docId; });
        if (tab == docTabs.end()) return;
        idx = static_cast<int>(tab - docTabs.begin());
    }
    if (idx == activeTab && asmPanels) asmPanels->closeAllToolForms(*this);
    DocTab closing = docTabs[idx];
    core::forgetDocMesh(closing.docId);
    // Multi-document: keep the closing tab's session alive past this erase until any async RPC its
    // PM / sketch / evaluate has in flight has drained (their completion lambdas capture `this`).
    // sweepRetiredSessions() releases it once rpc is idle. Harmless for a session with no pending
    // call (cleared next frame).
    if (closing.session) retiredSessions.push_back({rpc.issuedSeq(), closing.session});

    // The daemon answers a close with detached:true when the doc SURVIVED it — another
    // client is editing it, or (2026-07-28) a live agent run owns it between its
    // per-turn worker processes. That is the only honest signal that the user's close
    // dropped a view rather than the document: it keeps the part listed in the
    // Artifacts panel with a Reopen action, and stops openMirrorTab from re-revealing
    // the tab on the agent's very next edit. A doc that really closed records nothing.

    // Tell the worker to drop the document from its registry. (Best-effort: a failure still removes
    // the host tab so the UI never wedges on a doc the user asked to close.) A Drawing tab lives in
    // the separate drawing registry, so it closes via drawing_close {doc_id: <drawing id>}.
    if (engineClosed) {
        // Nothing left to tell the worker.
    } else if (closing.kind == DocTab::TabKind::Drawing) {
        if (!closing.drawingDocId.empty()) {
            const std::string id = closing.drawingDocId;
            rpc.call("drawing_close", {{"doc_id", id}}, [this, id](const core::RpcResult& r) {
                if (!r.ok) addLog("[tabs] drawing_close failed for " + id + ": " + r.err);
            });
        }
    } else if (closing.kind == DocTab::TabKind::Schematic ||
               closing.kind == DocTab::TabKind::PCB) {
        // An ECAD tab lives in the worker's separate ecad_* registry, so it closes via
        // ecad_close {doc_id: <ecad id>} (analogue of drawing_close for the drawing registry).
        if (!closing.ecadDocId.empty()) {
            const std::string id = closing.ecadDocId;
            rpc.call("ecad_close", {{"doc_id", id}}, [this, id](const core::RpcResult& r) {
                if (!r.ok) addLog("[tabs] ecad_close failed for " + id + ": " + r.err);
            });
        }
        // If this was the doc the editor is pointing at, drop the AppState reflection so a stale id
        // can't drive the panel after the tab is gone (a neighbor switch re-points it if needed).
        if (ecadDocId == closing.ecadDocId) { ecadDocId.clear(); ecadRevision = -1; }
    } else if ((closing.aiHandoff || detachOnly) && engine::daemonMode()) {
        // Closing a presentation releases our view, never the agent's document.
        core::queueMirrorClose(*this, closing.docId, closing.displayTitle(), true);
    } else {
        const std::string id = closing.docId;
        auto done = [this, id, title = closing.displayTitle()](const core::RpcResult& r) {
            if (!r.ok) addLog("[tabs] doc_close failed for " + id + ": " + r.err);
            else if (r.result.is_object() && r.result.value("detached", false) && !id.empty()) {
                dismissedMirrorDocs[id] = title;
                if (r.result.contains("note"))
                    addLog("[tabs] " + id + ": " +
                           r.result.value("note", std::string("detached")));
            }
        };
        if (engine::daemonMode() && id.rfind("doc-cpp", 0) == 0)
            rpc.callPrimary("doc_close", {{"doc_id", id}}, std::move(done));
        else
            rpc.call("doc_close", {{"doc_id", id}}, std::move(done));
    }

    const bool closingActive = (idx == activeTab);
    docTabs.erase(docTabs.begin() + idx);

    if (docTabs.empty()) {
        // Last tab closed → return to the empty/start state the app shows on launch. The closing
        // doc's session (still ref-held by `closing`) destructs on return; nothing to cancel since
        // its worker doc was already closed above. Point the active subsystems back at the fallbacks.
        activeTab = -1;
        reseatActiveSubsystems(nullptr);
        docMirror.reset();
        clearViewportForNewDoc();
        if (renderer) renderer->discardCachedMeshes(closing.docId);
        addLog("[tabs] closed last document — empty start state");
        return;
    }

    if (closingActive) {
        // Return to the tab the user was on before this one. With no usable history,
        // fall back to a neighbor: the tab now at the same index, else the new last tab.
        // switchToTab does the full re-point + viewport refresh.
        int next = mostRecentTab(*this, tabMruKey(closing));
        if (next < 0) next = idx < (int)docTabs.size() ? idx : (int)docTabs.size() - 1;
        activeTab = -1;            // force switchToTab to do a real switch (don't early-out)
        switchToTab(next);
    } else {
        // A background tab closed: the active doc is unchanged; just fix up the active index. The
        // active session lives on the heap (shared_ptr), so erasing a different tab from the vector
        // does not invalidate the st.propertyManager/sketchMode/evaluate borrows — but re-seat
        // defensively in case the index shift moved which session activeTab resolves to.
        if (idx < activeTab) --activeTab;
        reseatActiveSubsystems(activeSession());
    }
    if (renderer) renderer->discardCachedMeshes(closing.docId);
    addLog("[tabs] closed '" + closing.title + "'");
}

void AppState::dropBlankStarterTabs(int keepIdx) {
    // Identify the keep tab by docId so the index stays valid across the erase below.
    const std::string keepId = (keepIdx >= 0 && keepIdx < (int)docTabs.size())
                                   ? docTabs[keepIdx].docId : std::string();
    for (int i = (int)docTabs.size() - 1; i >= 0; --i) {
        const DocTab& t = docTabs[i];
        if (t.docId == keepId) continue;                       // never drop the just-opened doc
        if (t.isStarter && !t.dirty && t.path.empty()) {       // untouched launch example → discard
            addLog("[tabs] discarding blank starter '" + t.displayTitle() + "' (real file opened)");
            closeDocTab(i);
        }
    }
}

void AppState::discardWorkspaceStarter(Workspace leftWs) {
    using K = DocTab::TabKind;
    auto kindMatches = [&](K k) {
        switch (leftWs) {
            case Workspace::Model:       return k == K::Part || k == K::Assembly;
            case Workspace::Drawing:     return k == K::Drawing;
            default:                     return false;
        }
    };
    // Reverse scan so a close doesn't shift the indices we haven't visited yet.
    for (int i = (int)docTabs.size() - 1; i >= 0; --i) {
        if ((int)docTabs.size() <= 1) break;                 // never strand the user with zero docs
        const DocTab& t = docTabs[i];
        if (!t.isStarter || t.dirty || !t.path.empty()) continue;  // touched / saved → keep
        if (!kindMatches(t.kind)) continue;
        addLog("[tabs] discarding untouched starter '" + t.displayTitle() + "' on leaving workspace");
        closeDocTab(i);   // tears down the engine-side doc (doc_close / ecad_close / drawing_close)
    }
}

namespace {
bool tabMatchesDirtyId(const AppState::DocTab& tab, const std::string& id) {
    if (id.empty()) return false;
    if (tab.kind == AppState::DocTab::TabKind::Drawing) return tab.drawingDocId == id;
    if (tab.kind == AppState::DocTab::TabKind::Schematic ||
        tab.kind == AppState::DocTab::TabKind::PCB) return tab.ecadDocId == id;
    return tab.docId == id;
}
}

void AppState::markHumanEdit(const std::string& docId, int revision) {
    for (auto& tab : docTabs) {
        if (!tabMatchesDirtyId(tab, docId)) continue;
        tab.dirty = true;
        tab.lastHumanEditRevision = std::max(tab.lastHumanEditRevision, revision);
        ++tab.humanEditGeneration;
        tab.historyCleared = false;
        if (tab.aiHandoff) tab.userAdopted = true;
        return;
    }
}

void AppState::markSaved(const std::string& docId, int savedRevision, const std::string& path) {
    for (auto& tab : docTabs) {
        if (!tabMatchesDirtyId(tab, docId)) continue;
        if (!path.empty()) tab.path = path;
        if (savedRevision >= tab.lastHumanEditRevision && !hasPendingHumanMutations(docId)) {
            tab.dirty = false;
            tab.lastHumanEditRevision = -1;
            tab.lastHumanMetadataRevision = -1;
        }
        return;
    }
}

void AppState::applyHumanDirty(const std::string& docId, bool humanDirty) {
    for (auto& tab : docTabs) {
        if (!tabMatchesDirtyId(tab, docId)) continue;
        if (humanDirty) {
            tab.dirty = true;
            tab.lastHumanEditRevision = std::max(tab.lastHumanEditRevision, 0);
        } else if (!hasPendingHumanMutations(docId)) {
            tab.dirty = false;
            tab.lastHumanEditRevision = -1;
            tab.lastHumanMetadataRevision = -1;
        }
        return;
    }
}

void AppState::beginHumanMutation(const std::string& docId) {
    if (!docId.empty()) ++pendingHumanMutations[docId];
}

void AppState::endHumanMutation(const std::string& docId) {
    auto it = pendingHumanMutations.find(docId);
    if (it != pendingHumanMutations.end() && --it->second == 0)
        pendingHumanMutations.erase(it);
}

bool AppState::hasPendingHumanMutations(const std::string& docId) const {
    return docId.empty() ? !pendingHumanMutations.empty() :
                           pendingHumanMutations.count(docId) != 0;
}

void AppState::markEcadTabDirty(const std::string& ecadDocId) {
    if (ecadDocId.empty() || ecadDocId != this->ecadDocId) return;
    markHumanEdit(ecadDocId, ecadRevision);
}


void AppState::ensureActiveTab() {
    // A Drawing tab is active: the mirror still points at the drawing's SOURCE part (we never
    // re-pointed it), so the reconcile below would steal focus back to that part's tab. Leave the
    // drawing active — the central area is showing its 2D sheet.
    if (activeTabIsDrawing()) return;
    // Wave 2: same for a Schematic/PCB tab — the DocMirror points at whatever part was last active
    // behind the ECAD editor (or nothing), so reconciling would yank focus off the ECAD tab. The
    // ECAD editor owns the center; leave the ECAD tab active.
    if (activeTabIsEcad()) return;
    if (!docMirror.hasDoc()) return;          // empty start state — nothing to track
    // An async switch-in is showing its shell while its doc_activate is outstanding; the mirror
    // still holds the leaving doc. Re-pointing here snapped the strip back to that doc one frame
    // after every click whose activation took longer than a frame (switch_hold.h).
    if (activeTab >= 0 && activeTab < (int)docTabs.size() &&
        switchHold.keepsActiveTab(docTabs[activeTab].docId, docMirror.docId()))
        return;
    int idx = tabIndexForActiveDoc();
    if (idx >= 0) {
        // The mirror's doc already has a tab. Make sure it's the active one (a doc-creating path
        // may have re-pointed the mirror without going through switchToTab) and keep its title in
        // step with the live tree (renames, agent-built names). Ensure the tab has a session and the
        // active-subsystem borrows resolve to it (idempotent when the active tab didn't change).
        const bool changed = idx != activeTab;
        if (changed) noteLeavingTab(*this);
        activeTab = idx;
        ensureTabSession(docTabs[idx]);
        reseatActiveSubsystems(docTabs[idx].session.get());
        if (changed) syncActiveTabTitle();
        return;
    }
    // The mirror points at a document with no tab — adopt it. We can't tell part vs assembly from
    // the id alone, so read the schema from the tree.
    bool isAsm = docMirror.tree().is_object() &&
                 (docMirror.tree().value("schema", std::string()) == "aicad.asm/1");
    addDocTab(isAsm);
}

void AppState::syncActiveTabTitle() {
    if (activeTab < 0 || activeTab >= (int)docTabs.size()) return;
    DocTab& t = docTabs[activeTab];
    if (t.kind == DocTab::TabKind::Drawing) return;  // drawing keeps its own name, not the mirror's
    // Wave 2: ECAD tabs keep their own name too — their doc lives in the ecad_* registry, not the
    // DocMirror, so the DocMirror tree's name (a part's) must not overwrite the schematic/PCB title.
    if (t.kind == DocTab::TabKind::Schematic || t.kind == DocTab::TabKind::PCB) return;
    // Mid-open: DocMirror::adoptOpenResponse notifies before applyOpenedDoc creates/activates the
    // new tab, so activeTab can still be the previous doc while the mirror already points at the
    // new one. Refuse to rewrite the lagging tab's title from the wrong tree.
    if (t.docId != docMirror.docId()) return;
    const auto& tree = docMirror.tree();
    if (!tree.is_object()) {
        t.isAssembly = false;
        if (t.title != "Part1") t.title = "Part1";
        return;
    }
    const auto schema = tree.find("schema");
    t.isAssembly = schema != tree.end() && schema->is_string() && *schema == "aicad.asm/1";
    const auto name = tree.find("name");
    if (name != tree.end() && name->is_string() && !name->get_ref<const std::string&>().empty()) {
        const auto& title = name->get_ref<const std::string&>();
        if (t.title != title) t.title = title;
    } else {
        const char* title = t.isAssembly ? "Assembly1" : "Part1";
        if (t.title != title) t.title = title;
    }
}

// ---------------------------------------------------------------------------------------------
// DRAWINGS module
// ---------------------------------------------------------------------------------------------

void AppState::makeDrawing() {
    // Guard: need an active PART/ASM tab to project from.
    if (activeTab < 0 || activeTab >= (int)docTabs.size() ||
        docTabs[activeTab].kind == DocTab::TabKind::Drawing || !docMirror.hasDoc()) {
        toast(ui::ToastLevel::Warn, "Open a part first, then Make Drawing");
        return;
    }
    const std::string sourceId = docMirror.docId();
    const std::string sourceName = docTabs[activeTab].title;
    std::string titleUpper = sourceName;
    for (char& c : titleUpper)
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');

    // ONE engine call builds the complete professional sheet: frame + title block (ANSI B in an
    // inch session, ISO A3 otherwise), third-angle front/top/right + iso laid out at a standard
    // scale, auto-dimensions and hole callouts. The response carries the full drawing_get, so no
    // follow-up fetch is needed.
    nlohmann::json res;
    std::string err;
    const nlohmann::json params = {
        {"source_doc_id", sourceId},
        {"spec", {{"name", sourceName + " - Drawing"},
                  {"sheet", ips() ? "B" : "A3"},
                  {"views", nlohmann::json::array({"front", "top", "right", "iso"})},
                  {"model_items", true},
                  {"hole_callouts", true},
                  {"projection", "third"},
                  {"title", {{"title", titleUpper}}}}},
    };
    if (!worker.call("drawing_make", params, res, err) || !res.is_object() || res.contains("code")) {
        const std::string msg = res.is_object() && res.contains("message") ? jstr(res, "message") : err;
        addLog("[draw] drawing_make failed: " + msg);
        toast(ui::ToastLevel::Error, "Make Drawing failed: " + (msg.empty() ? "engine error" : msg));
        return;
    }
    const std::string drawingId = jstr(res, "doc_id");
    if (drawingId.empty() || !res.contains("drawing") || !res["drawing"].is_object()) {
        addLog("[draw] drawing_make returned no drawing");
        toast(ui::ToastLevel::Error, "Make Drawing failed: no drawing returned");
        return;
    }
    nlohmann::json drawingDoc = std::move(res["drawing"]);
    // An IPS session gets an inch drawing: the engine seeds the drawing's units from the source
    // doc's stored system, which can still read MMGS while the user works in inches. Re-unit it
    // (dimension text + the frame's unit note) before the sheet is first shown.
    if (ips()) {
        std::string sys;
        if (drawingDoc.contains("tree") && drawingDoc["tree"].is_object() &&
            drawingDoc["tree"].contains("units") && drawingDoc["tree"]["units"].is_object())
            sys = jstr(drawingDoc["tree"]["units"], "system");
        if (sys != "IPS") {
            nlohmann::json ures;
            std::string uerr;
            if (worker.call("drawing_set_units", {{"doc_id", drawingId}, {"system", "IPS"}}, ures,
                            uerr) &&
                ures.is_object() && ures.contains("drawing") && ures["drawing"].is_object())
                drawingDoc = std::move(ures["drawing"]);
            else
                addLog("[draw] drawing_set_units IPS failed: " + uerr);
        }
    }
    std::string drawingName;
    if (drawingDoc.contains("tree") && drawingDoc["tree"].is_object())
        drawingName = jstr(drawingDoc["tree"], "name");
    if (drawingName.empty()) drawingName = sourceName + " - Drawing";

    int nViews = 0, nDims = 0;
    if (drawingDoc.contains("sheets") && drawingDoc["sheets"].is_array())
        for (const auto& sh : drawingDoc["sheets"])
            if (sh.is_object() && sh.contains("views") && sh["views"].is_array())
                for (const auto& v : sh["views"]) {
                    if (!v.is_object() || jstr(v, "type") == "table_overlay") continue;
                    ++nViews;
                    if (v.contains("annotations") && v["annotations"].is_array())
                        nDims += (int)v["annotations"].size();
                }

    DocTab t;
    t.kind = DocTab::TabKind::Drawing;
    t.title = drawingName;
    t.drawingDocId = drawingId;
    t.sourceDocId = sourceId;
    t.drawingDoc = std::move(drawingDoc);
    t.drawNeedFit = true;
    // Park the source part's edit/display state before the drawing tab takes focus (it stays loaded
    // behind the sheet), then push the drawing tab and fall the CAD subsystems back to the singletons.
    noteLeavingTab(*this);
    parkActiveCadSession(*this);
    // The source now feeds a drawing: it is no longer an "untouched starter" that leaving the
    // Model workspace may discard (that would close the drawing's source part).
    docTabs[activeTab].isStarter = false;
    docTabs.push_back(std::move(t));
    markHumanEdit(drawingId, docTabs.back().drawingDoc.value("revision", 0));
    activeTab = (int)docTabs.size() - 1;
    reseatActiveSubsystems(nullptr);
    // Same landing as switchToTab() for a drawing tab: the sheet lives in the Drawing workspace,
    // with the contextual View Layout ribbon forward (never a stale Sketch/Assembly tab).
    activeWorkspace = Workspace::Drawing;
    animActive = false;
    ribbonTab = RT_ViewLayout;
    addLog("[draw] created drawing '" + drawingName + "' (" + drawingId + ", " +
           std::to_string(nViews) + " views, " + std::to_string(nDims) + " annotations) from " +
           sourceId);
    toast(ui::ToastLevel::Info,
          "Drawing created \xE2\x80\x94 " + std::to_string(nViews) + " view" +
              (nViews == 1 ? "" : "s") + (nDims > 0 ? ", auto-dimensioned" : ""));
}

void AppState::refreshDrawingTab(int idx) {
    if (idx < 0 || idx >= (int)docTabs.size()) return;
    DocTab& t = docTabs[idx];
    if (t.kind != DocTab::TabKind::Drawing || t.drawingDocId.empty()) return;
    nlohmann::json res;
    std::string err;
    if (worker.call("drawing_get", {{"doc_id", t.drawingDocId}}, res, err) && res.is_object()) {
        t.drawingDoc = std::move(res);
        // The source may have changed components/quantities; invalidate the cached BOM so the next
        // BOM open re-fetches. (W13: drawing_bom reads the live source assembly.)
        t.bomFetched = false;
    } else {
        addLog("[draw] refresh drawing_get failed for " + t.drawingDocId + ": " + err);
        // Keep the previously-cached drawing so the sheet doesn't blank on a transient failure.
    }
}

void AppState::fetchDrawingTabAsync(const std::string& drawingDocId) {
    if (drawingDocId.empty()) return;
    for (DocTab& t : docTabs)
        if (t.kind == DocTab::TabKind::Drawing && t.drawingDocId == drawingDocId) {
            if (t.drawFetching) return;  // one projection in flight per drawing is enough
            t.drawFetching = true;
        }
    rpc.call("drawing_get", {{"doc_id", drawingDocId}},
             [this, drawingDocId](const core::RpcResult& r) {
                 for (DocTab& t : docTabs) {
                     if (t.kind != DocTab::TabKind::Drawing || t.drawingDocId != drawingDocId)
                         continue;
                     t.drawFetching = false;
                     if (!r.ok || !r.result.is_object()) {
                         // Keep the cached sheet so it doesn't blank on a transient failure.
                         addLog("[draw] drawing_get failed for " + drawingDocId + ": " + r.err);
                         return;
                     }
                     if (!t.drawingDoc.contains("sheets")) t.drawNeedFit = true;  // first load
                     t.drawingDoc = r.result;
                     // The source may have changed components/quantities; refetch the BOM.
                     t.bomFetched = false;
                     return;
                 }
             },
             600000);
}

void AppState::adoptDrawingTab(const std::string& drawingDocId, const std::string& name,
                               const std::string& sourceDocId) {
    if (drawingDocId.empty()) return;
    // Already adopted? (a re-open of the same file should not stack duplicate drawing tabs)
    for (const auto& dt : docTabs)
        if (dt.kind == DocTab::TabKind::Drawing && dt.drawingDocId == drawingDocId) return;

    // The drawing is already registered by the engine (doc_open restore). Its sheets are
    // fetched when the tab is first shown (switchToTab), in the background: projecting each
    // restored drawing against the reopened part takes 10-25 s, and fetching all of them here
    // froze the window for minutes on open.
    const std::string title = name.empty() ? std::string("Drawing") : name;
    DocTab t;
    t.kind = DocTab::TabKind::Drawing;
    t.title = title;
    t.drawingDocId = drawingDocId;
    t.sourceDocId = sourceDocId;
    t.drawingDoc = nlohmann::json::object();
    t.drawNeedFit = true;
    docTabs.push_back(std::move(t));
    // Naming the drawing to the engine holds it open for this tab: a drawing restored with its
    // part and held by no client closes when the part closes. The sheet list is cheap (no
    // projection).
    rpc.call("drawing_list_sheets", {{"doc_id", drawingDocId}},
             [this, drawingDocId](const core::RpcResult& r) {
                 if (!r.ok) addLog("[draw] could not hold drawing " + drawingDocId + ": " + r.err);
             });
    // Do NOT switch activeTab — the reopened part should remain the active tab; the restored
    // drawing tabs sit alongside it for the user to click into.
    addLog("[draw] restored drawing tab '" + title + "' (" + drawingDocId + ") from " +
           sourceDocId);
}

void AppState::adoptStandaloneDrawingTab(const std::string& drawingDocId,
                                         const std::string& name,
                                         const std::string& sourceDocId,
                                         const std::string& path) {
    adoptDrawingTab(drawingDocId, name, sourceDocId);
    for (int i = 0; i < static_cast<int>(docTabs.size()); ++i) {
        DocTab& tab = docTabs[i];
        if (tab.kind != DocTab::TabKind::Drawing ||
            tab.drawingDocId != drawingDocId)
            continue;
        tab.path = path;
        switchToTab(i);
        addLog("[draw] opened standalone drawing '" + tab.title + "' from " + path);
        return;
    }
}
