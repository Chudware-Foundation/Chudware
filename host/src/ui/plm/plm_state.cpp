// PLM Project Hub — async state fetchers + cache invalidation.
//
// Every page reads only the cached rows on g_plmHub; these helpers refill them
// via st.rpc (async, drained on the GL thread). A mutation bumps
// g_plmHub.generation; each ensureX refetches when its cached generation is stale.
// All calls pass {"path": st.plmProjectPath()} — the vault worker is path-addressed.
#include "plm_hub.h"
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <string>
#include <unordered_map>
#include <vector>

#include "imgui.h"

#include "core/app_state.h"
#include "core/async_rpc.h"
#include "ui/doc_tabs.h"
#include "ui/feature_tree.h"
#include "ui/property_manager.h"
#include "ui/sim_manager.h"
#include "ui/sketch3d_mode.h"
#include "ui/sketch_mode.h"
#include "../settings_model.h"

namespace ui {
namespace {

nlohmann::json pathParam(AppState& st) {
    nlohmann::json p;
    p["path"] = st.plmProjectPath();
    return p;
}

std::string getStr(const nlohmann::json& j, const char* k) {
    auto it = j.find(k);
    if (it == j.end() || it->is_null()) return "";
    if (it->is_string()) return it->get<std::string>();
    return ui::form::inlineText(*it);
}

std::string getActor(const nlohmann::json& j, const char* k) {
    auto it = j.find(k);
    if (it == j.end() || it->is_null()) return "";
    if (it->is_object()) return getStr(*it, "display");
    if (it->is_string()) return it->get<std::string>();
    return "";
}

PlmItemRow parseItem(const nlohmann::json& it) {
    PlmItemRow r;
    r.itemId     = getStr(it, "item_id");
    r.path       = getStr(it, "path");
    r.kind       = getStr(it, "kind");
    r.docType    = getStr(it, "doc_type");
    r.partNumber = getStr(it, "part_number");
    r.rev        = getStr(it, "rev");
    r.lifecycle  = getStr(it, "lifecycle");
    r.workingRev = getStr(it, "working_rev");
    r.change     = getStr(it, "change");
    r.dirty      = it.value("dirty", false);
    if (auto rel = it.find("releases"); rel != it.end() && rel->is_array())
        for (const auto& x : *rel)
            r.releases.push_back({getStr(x, "rev"), getStr(x, "commit"),
                                  getStr(x, "released_at"), getStr(x, "lifecycle")});
    return r;
}

PlmEntryRow parseEntry(const nlohmann::json& e) {
    PlmEntryRow r;
    r.commit     = getStr(e, "commit");
    r.kind       = getStr(e, "kind");
    r.scope      = getStr(e, "scope");
    r.authoredAt = getStr(e, "authored_at");
    r.author     = getActor(e, "author");
    if (auto a = e.find("author"); a != e.end() && a->is_object())
        r.authorKind = getStr(*a, "kind");        // "user" | "ai" (history.py §3.4)
    r.message    = getStr(e, "message");
    r.summary    = getStr(e, "summary");
    if (auto rel = e.find("release"); rel != e.end() && rel->is_object()) {
        r.releaseItem = getStr(*rel, "item_id");
        r.releasePath = getStr(*rel, "path");
        r.releaseRev  = getStr(*rel, "rev");
    }
    return r;
}

PlmVersionNodeRow parseVersionNode(const nlohmann::json& e) {
    PlmVersionNodeRow r;
    r.commit       = getStr(e, "commit");
    r.kind         = getStr(e, "kind");
    r.scope        = getStr(e, "scope");
    r.authoredAt   = getStr(e, "authored_at");
    r.message      = getStr(e, "message");
    r.summary      = getStr(e, "summary");
    r.thumbnailRef = getStr(e, "thumbnail_ref");
    r.pin           = e.value("pin", false);
    if (auto p = e.find("parents"); p != e.end() && p->is_array())
        for (const auto& parent : *p)
            if (parent.is_string()) r.parents.push_back(parent.get<std::string>());
    if (auto a = e.find("author"); a != e.end() && a->is_object()) {
        r.author.kind = getStr(*a, "kind");
        r.author.id = getStr(*a, "id");
        r.author.display = getStr(*a, "display");
    }
    if (auto a = e.find("ai"); a != e.end() && a->is_object()) {
        r.ai.provider = getStr(*a, "provider");
        r.ai.model = getStr(*a, "model");
        r.ai.runId = getStr(*a, "run_id");
    }
    if (auto refs = e.find("refs"); refs != e.end() && refs->is_array())
        for (const auto& ref : *refs) {
            if (!ref.is_object()) continue;
            r.refs.push_back({getStr(ref, "type"), getStr(ref, "name")});
        }
    if (auto release = e.find("release"); release != e.end() && release->is_object()) {
        r.hasRelease = true;
        r.release.itemId = getStr(*release, "item_id");
        r.release.rev = getStr(*release, "rev");
    }
    return r;
}

// A release is two commits: the release itself, then a manifest back-fill that pins the rev
// to its commit (contract plm.md Appendix C.4). Showing both puts the same release on the
// graph twice, so the pin is folded into its parent: the pin's decorations (the branch and
// HEAD chips, since the pin is usually the tip) move onto the release node, and anything
// that pointed at the pin is re-parented to what the pin pointed at.
void collapseReleasePins(std::vector<PlmVersionNodeRow>& nodes) {
    std::unordered_map<std::string, std::vector<std::string>> pinParents;
    for (const auto& n : nodes)
        if (n.pin && !n.parents.empty()) pinParents[n.commit] = n.parents;
    for (auto& n : nodes) {
        if (n.pin) continue;
        std::vector<std::string> rewritten;
        for (const auto& parent : n.parents) {
            auto it = pinParents.find(parent);
            if (it == pinParents.end()) { rewritten.push_back(parent); continue; }
            for (const auto& grand : it->second)
                if (std::find(rewritten.begin(), rewritten.end(), grand) == rewritten.end())
                    rewritten.push_back(grand);
        }
        n.parents = std::move(rewritten);
    }
    // Carry each pin's refs onto the release commit it pinned before dropping it.
    for (const auto& n : nodes) {
        if (!n.pin || n.refs.empty()) continue;
        for (auto& target : nodes) {
            if (target.pin || n.parents.empty() || target.commit != n.parents.front()) continue;
            for (const auto& ref : n.refs) target.refs.push_back(ref);
        }
    }
    nodes.erase(std::remove_if(nodes.begin(), nodes.end(),
                               [](const PlmVersionNodeRow& n) { return n.pin; }),
                nodes.end());
}

bool versionRpcAbsent(const core::RpcResult& r) {
    if (!r.ok)
        return r.err.find("unknown") != std::string::npos ||
               r.err.find("not found") != std::string::npos ||
               r.err.find("method") != std::string::npos;
    if (!r.result.is_object()) return false;
    const std::string code = r.result.value("code", std::string());
    const std::string reason = r.result.value("reason", std::string());
    return code == "unknown_method" || code == "method_not_found" ||
           code == "not_implemented" || reason == "unknown_method" ||
           reason == "method_not_found" || reason == "not_implemented";
}

PlmTaskRow parseTask(const nlohmann::json& t) {
    PlmTaskRow r;
    r.id          = getStr(t, "id");
    r.title       = getStr(t, "title");
    r.status      = getStr(t, "status");
    r.priority    = getStr(t, "priority");
    r.assignee    = getActor(t, "assignee");
    r.milestoneId = getStr(t, "milestone_id");
    r.body        = getStr(t, "body");
    return r;
}

PlmIssueRow parseIssue(const nlohmann::json& i) {
    PlmIssueRow r;
    r.id       = getStr(i, "id");
    r.title    = getStr(i, "title");
    r.severity = getStr(i, "severity");
    r.state    = getStr(i, "state");
    r.assignee = getActor(i, "assignee");
    r.body     = getStr(i, "body");
    return r;
}

PlmMilestoneRow parseMilestone(const nlohmann::json& m) {
    PlmMilestoneRow r;
    r.id     = getStr(m, "id");
    r.title  = getStr(m, "title");
    r.status = getStr(m, "status");
    r.due    = getStr(m, "due");
    r.notes  = getStr(m, "notes");
    return r;
}

PlmGitFileRow parseGitFile(const nlohmann::json& f) {
    PlmGitFileRow r;
    r.path      = getStr(f, "path");
    r.xy        = getStr(f, "xy");
    r.staged    = f.value("staged", false);
    r.unstaged  = f.value("unstaged", false);
    r.untracked = f.value("untracked", false);
    return r;
}

PlmGitCommitRow parseGitCommit(const nlohmann::json& c) {
    PlmGitCommitRow r;
    r.hash    = getStr(c, "hash");
    r.author  = getStr(c, "author");
    r.date    = getStr(c, "date");
    r.subject = getStr(c, "subject");
    return r;
}

PlmGitRefRow parseGitRef(const nlohmann::json& x) {
    PlmGitRefRow r;
    r.number = x.value("number", 0);
    r.title  = getStr(x, "title");
    r.state  = getStr(x, "state");
    r.author = getStr(x, "author");
    r.branch = getStr(x, "branch");
    return r;
}

// ---- Team & Sync parsers (plm_status remotes/locks — contracts/plm.md §6) -------

PlmRemoteRow parseRemote(const nlohmann::json& x) {
    PlmRemoteRow r;
    r.id       = getStr(x, "id");
    r.kind     = getStr(x, "kind");
    r.url      = getStr(x, "url");
    r.name     = getStr(x, "name");
    if (auto id = x.find("identity"); id != x.end() && id->is_object()) {
        r.identityUserId  = getStr(*id, "user_id");
        r.identityDisplay = getStr(*id, "display");
    }
    if (auto c = x.find("capabilities"); c != x.end() && c->is_array()) {
        for (const auto& cap : *c) {
            if (!cap.is_string()) continue;
            const std::string s = cap.get<std::string>();
            if (s == "snapshot_sync")  r.canSync = true;
            if (s == "advisory_locks") r.canLock = true;
            if (s == "live_coedit")    r.canLive = true;
        }
    } else {
        // Profile predating capabilities: sync always existed; never advertise
        // locks the service has not confirmed.
        r.canSync = true;
    }
    // Live editing is kind + capability driven (manifest.remote_mode). A live
    // remote's own snapshot capability is server-internal: sync/locks against
    // it are refused (live_join_required), so never advertise those controls.
    r.canLive = r.canLive && r.kind == "plm-server";
    if (r.canLive) { r.canSync = false; r.canLock = false; }
    return r;
}

PlmLockRow parseLock(const nlohmann::json& x) {
    PlmLockRow l;
    l.itemId     = getStr(x, "item_id");
    l.userId     = getStr(x, "user_id");
    l.display    = getStr(x, "display");
    l.acquiredAt = getStr(x, "acquired_at");
    l.expiresAt  = getStr(x, "expires_at");
    return l;
}

// Keep each fan-out single-flight until every response has arrived. Returns whether the
// payload may be applied: only an answer for the current project. An answer that an
// invalidation overtook still applies (stale-while-revalidate, see plmEnsureOverview) —
// gitGen/gitDetailsGen already lag, so the next ensure schedules one fresh batch.
bool finishGitFetch(bool details, const std::string& proj, AppState& st) {
    auto& H = g_plmHub;
    int& pending = details ? H.gitDetailsPending : H.gitPending;
    bool& loading = details ? H.gitDetailsLoading : H.gitLoading;
    loading = --pending != 0;
    return proj == st.plmProjectPath();
}

}  // namespace

bool plmOk(const core::RpcResult& r, std::string& hint) {
    if (!r.ok) {
        hint = r.err.empty() ? "the service did not respond" : r.err;
        return false;
    }
    if (r.result.is_object() && !r.result.value("ok", true)) {
        std::string reason = r.result.value("reason", std::string());
        hint = r.result.value("hint", reason.empty() ? std::string("that could not be done")
                                                      : reason);
        return false;
    }
    return true;
}

std::string plmReason(const core::RpcResult& r) {
    if (r.ok && r.result.is_object() && !r.result.value("ok", true))
        return r.result.value("reason", std::string());
    return "";
}

std::string plmNiceTime(const std::string& iso) {
    // Shorten an ISO timestamp (2026-07-07T19:54:28Z) to "2026-07-07  19:54".
    if (iso.size() < 16 || iso[10] != 'T') return iso;
    return iso.substr(0, 10) + "  " + iso.substr(11, 5);
}

long long plmIsoToUnix(const std::string& iso) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6)
        return 0;
    // Days-from-civil (Howard Hinnant) — UTC math without the timegm portability trap.
    y -= mo <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (unsigned)(mo + (mo > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return ((long long)era * 146097 + (long long)doe - 719468) * 86400LL +
           h * 3600LL + mi * 60LL + s;
}

bool plmLockLive(const PlmLockRow& l) {
    if (l.expiresAt.empty()) return true;       // no expiry recorded → treat as live
    const long long exp = plmIsoToUnix(l.expiresAt);
    if (exp == 0) return true;                  // unparsable → warn rather than hide
    return exp > (long long)std::time(nullptr);
}

const PlmRemoteRow* plmTeamLockRemote() {
    for (const auto& rm : g_plmHub.remotes)
        if (rm.canLock && !rm.canLive) return &rm;
    return nullptr;
}

const PlmRemoteRow* plmTeamLiveRemote() {
    for (const auto& rm : g_plmHub.remotes)
        if (rm.canLive) return &rm;
    return nullptr;
}

std::string plmTeamFriendlyError(const std::string& reason, const std::string& hint) {
    if (reason == "remote_unreachable")
        return "The shared location could not be reached. Check the folder or "
               "address and your connection, then try again.";
    if (reason == "remote_auth")
        return "The shared location refused access. Sign in or check your "
               "permissions, then try again.";
    if (reason == "contended")
        return "The shared project kept changing — try again in a moment.";
    if (reason == "locked")
        return hint.empty() ? "Someone else is editing this design." : hint;
    if (reason == "not_found")
        return "That shared location is not set up in this project.";
    if (reason == "no_vault")
        return "Project history is not available on this machine.";
    // Unknown reason: pass the hint through only when it reads like plain
    // language — transport internals never reach the user (contract §8.1).
    static const char* kLeaky[] = {"git", "Git", "GIT", "dulwich", "stderr",
                                   "refs/", "fatal:", "HEAD", "repo"};
    for (const char* t : kLeaky)
        if (hint.find(t) != std::string::npos)
            return "Something went wrong talking to the shared location.";
    return hint.empty() ? "Something went wrong talking to the shared location."
                        : hint;
}

void plmInvalidate() { g_plmHub.generation++; }

std::string plmProjectName(AppState& st) {
    std::string p = st.plmProjectPath();
    if (p.empty()) return "";
    while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.pop_back();
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}

void plmEnsureOverview(AppState& st) {
    auto& H = g_plmHub;
    // Every hub page enters here before dispatch. Capture on-disk changes once
    // when binding a project, including explicit folder picks and restored paths.
    // No-op when the working tree matches history.
    // Record outside changes only after the first overview has landed. A cold discovery/save
    // must not sit ahead of all visible page reads on the shared FIFO.
    const std::string proj = st.plmProjectPath();
    if (!proj.empty() && H.ovProject == proj && proj != H.outsideRecordedFor &&
        st.workerStarted) {
        H.outsideRecordedFor = proj;
        H.outsideLoading = true;
        H.outsideErr.clear();
        st.rpc.call("plm_record_outside", pathParam(st), [proj, &st](const core::RpcResult& r) {
            if (g_plmHub.outsideRecordedFor != proj) return;
            g_plmHub.outsideLoading = false;
            if (proj != st.plmProjectPath()) return;
            if (!plmOk(r, g_plmHub.outsideErr)) return;
            if (r.result.value("committed", false)) plmInvalidate();
        });
    }
    if (H.ovLoading || H.ovGen == H.generation) return;
    H.ovLoading = true;
    const int gen = H.generation;
    if (proj.empty() || !st.workerStarted) { H.ovLoading = false; return; }
    st.rpc.call("plm_overview", pathParam(st), [gen, proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.ovLoading = false;
        // A different project's answer is never shown. An answer for this project that an
        // invalidation overtook (a save, a checkpoint) is still shown — it is at most one
        // mutation old — and ovGen stays behind so the next frame refetches. Dropping it
        // instead left every card on "Loading" for as long as saves kept arriving faster than
        // the shared worker lane could answer.
        if (proj != st.plmProjectPath()) return;
        if (gen == H.generation) H.ovGen = gen;
        if (!plmOk(r, H.ovErr)) return;
        H.ovErr.clear();
        PlmOverview ov;
        const auto& res = r.result;
        if (auto c = res.find("counts"); c != res.end() && c->is_object()) {
            ov.itemsCount     = c->value("items", 0);
            ov.dirtyCount     = c->value("dirty", 0);
            ov.openTasks      = c->value("open_tasks", 0);
            ov.openIssues     = c->value("open_issues", 0);
            ov.openMilestones = c->value("open_milestones", 0);
        }
        ov.aiMode = getStr(res, "ai_mode");
        if (auto d = res.find("dirty_items"); d != res.end() && d->is_array())
            for (const auto& it : *d) ov.dirtyItems.push_back(parseItem(it));
        if (auto e = res.find("recent_entries"); e != res.end() && e->is_array())
            for (const auto& en : *e) ov.recent.push_back(parseEntry(en));
        if (auto t = res.find("open_tasks"); t != res.end() && t->is_array())
            for (const auto& tk : *t) ov.tasks.push_back(parseTask(tk));
        if (auto m = res.find("next_milestone"); m != res.end() && m->is_object()) {
            ov.nextMilestone = getStr(*m, "title");
            ov.nextMilestoneDue = getStr(*m, "due");
        }
        H.overview = std::move(ov);
        H.ovProject = proj;
    });
}

void plmEnsureItems(AppState& st) {
    auto& H = g_plmHub;
    const std::string proj = st.plmProjectPath();
    if (proj.empty() || H.itemsLoading ||
        (H.itemsGen == H.generation && H.itemsProjectDir == proj)) return;
    H.itemsLoading = true;
    int gen = H.generation;
    st.rpc.call("plm_item_list", pathParam(st), [gen, proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.itemsLoading = false;
        // Same stale-while-revalidate rule as plmEnsureOverview: never another project's
        // rows, but an overtaken answer for this project still replaces the spinner.
        if (proj != st.plmProjectPath()) return;
        if (gen == H.generation) H.itemsGen = gen;
        H.itemsProjectDir = proj;
        if (!plmOk(r, H.itemsErr)) return;
        H.itemsErr.clear();
        H.items.clear();
        H.untracked.clear();
        ++H.itemsRevision;
        if (auto it = r.result.find("items"); it != r.result.end() && it->is_array())
            for (const auto& row : *it) H.items.push_back(parseItem(row));
        if (auto it = r.result.find("untracked"); it != r.result.end() && it->is_array())
            for (const auto& row : *it) H.untracked.push_back(parseItem(row));
    });
}

void plmEnsureHistory(AppState& st) {
    auto& H = g_plmHub;
    if (H.histLoading || H.histGen == H.generation) return;
    H.histLoading = true;
    int gen = H.generation;
    const int scope = H.histScope;
    const std::string item = H.histItemFilter;
    nlohmann::json p = pathParam(st);
    p["limit"] = 100;
    p["scope"] = (H.histScope == 1) ? "planning" : (H.histScope == 2) ? "all" : "design";
    if (!H.histItemFilter.empty()) p["item_id"] = H.histItemFilter;
    const std::string proj = st.plmProjectPath();
    st.rpc.call("plm_history", p, [gen, scope, item, proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.histLoading = false;
        if (scope != H.histScope || item != H.histItemFilter || proj != st.plmProjectPath())
            return;
        if (gen == H.generation) H.histGen = gen;
        if (!plmOk(r, H.histErr)) return;
        H.histErr.clear();
        H.history.clear();
        ++H.historyRevision;
        if (auto e = r.result.find("entries"); e != r.result.end() && e->is_array())
            for (const auto& en : *e) H.history.push_back(parseEntry(en));
    });
}

void plmEnsureWhereUsed(AppState& st) {
    auto& H = g_plmHub;
    if (H.wuTarget.empty()) return;
    if (H.wuLoading || (H.wuGen == H.generation && H.wuFor == H.wuTarget)) return;
    H.wuLoading = true;
    const int gen = H.generation;
    const std::string target = H.wuTarget;
    nlohmann::json p = pathParam(st);
    p["item_id"] = target;   // direct consumers only — never inferred relationships
    st.rpc.call("plm_where_used", p, [gen, target](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.wuLoading = false;
        if (gen != H.generation || target != H.wuTarget) return;
        H.wuGen = gen;
        H.wuFor = target;
        H.wuRows.clear();
        if (!plmOk(r, H.wuErr)) return;
        H.wuErr.clear();
        if (auto c = r.result.find("consumers"); c != r.result.end() && c->is_array())
            for (const auto& row : *c) {
                if (!row.is_object()) continue;
                PlmWhereUsedRow w;
                w.itemId     = getStr(row, "item_id");
                w.kind       = getStr(row, "kind");
                w.path       = getStr(row, "path");
                w.partNumber = getStr(row, "part_number");
                w.via        = getStr(row, "via");
                w.count      = row.value("count", 1);
                H.wuRows.push_back(std::move(w));
            }
    });
}

void plmEnsureVersionGraph(AppState& st) {
    auto& V = g_plmHub.versionsGraph;
    if (!V.available || V.loading || V.gen == g_plmHub.generation) return;
    V.loading = true;
    const int gen = g_plmHub.generation;
    const int scope = V.scope;
    // Project switches reset V and can start a replacement before this reply.
    static unsigned long long latestRequest = 0;
    const auto request = ++latestRequest;
    nlohmann::json p = pathParam(st);
    p["limit"] = 400;
    p["scope"] = (V.scope == 0) ? "design" : (V.scope == 1) ? "planning" : "all";
    st.rpc.call("plm_version_graph", p, [gen, scope, request](const core::RpcResult& r) {
        auto& V = g_plmHub.versionsGraph;
        if (request != latestRequest) return;
        V.loading = false;
        if (gen != g_plmHub.generation || scope != V.scope) return;
        V.gen = gen;
        if (versionRpcAbsent(r)) {
            V.available = false;
            V.err = "Versions are not supported by this service.";
            return;
        }
        if (!plmOk(r, V.err)) return;
        V.err.clear();
        V.head = getStr(r.result, "head");
        V.activeBranch = getStr(r.result, "active_branch");
        V.truncated = r.result.value("truncated", false);
        V.nodes.clear();
        V.branches.clear();
        V.versions.clear();
        if (auto nodes = r.result.find("nodes"); nodes != r.result.end() && nodes->is_array())
            for (const auto& node : *nodes) V.nodes.push_back(parseVersionNode(node));
        collapseReleasePins(V.nodes);
        if (auto branches = r.result.find("branches");
            branches != r.result.end() && branches->is_array())
            for (const auto& b : *branches) {
                if (!b.is_object()) continue;
                PlmVersionBranchRow row;
                row.name = getStr(b, "name");
                row.head = getStr(b, "head");
                row.current = b.value("current", false);
                row.createdAt = getStr(b, "created_at");
                row.from = getStr(b, "from");
                row.ahead = b.value("ahead", 0);
                row.behind = b.value("behind", 0);
                row.mergeBase = getStr(b, "merge_base");
                V.branches.push_back(std::move(row));
            }
        if (auto versions = r.result.find("versions");
            versions != r.result.end() && versions->is_array())
            for (const auto& v : *versions) {
                if (!v.is_object()) continue;
                PlmNamedVersionRow row;
                row.name = getStr(v, "name");
                row.commit = getStr(v, "commit");
                row.createdAt = getStr(v, "created_at");
                row.author = getStr(v, "author");
                row.message = getStr(v, "message");
                V.versions.push_back(std::move(row));
            }
        if (V.selected.empty() && !V.nodes.empty()) V.selected = V.nodes.front().commit;
    });
}

void plmEnsurePlanning(AppState& st) {
    auto& H = g_plmHub;
    if (H.planLoading || H.planGen == H.generation) return;
    H.planLoading = true;
    const int gen = H.generation;
    H.planGen = gen;
    H.planErr.clear();
    H.planPending = 3;
    const std::string proj = st.plmProjectPath();
    auto call = [&](const char* entity, int slot) {
        nlohmann::json p = pathParam(st);
        p["op"] = "list";
        p["entity"] = entity;
        st.rpc.call("plm_plan", p, [slot, proj, &st](const core::RpcResult& r) {
            auto& H = g_plmHub;
            H.planLoading = --H.planPending != 0;
            // Stale-while-revalidate (see plmEnsureOverview): planGen already lags an
            // invalidation, so the next ensure refetches; this answer still fills the cards.
            if (proj != st.plmProjectPath()) return;
            std::string h;
            if (plmOk(r, h)) {
                if (auto it = r.result.find("items"); it != r.result.end() && it->is_array()) {
                    if (slot == 0) { H.allTasks.clear();
                        for (const auto& t : *it) H.allTasks.push_back(parseTask(t)); }
                    else if (slot == 1) { H.issues.clear();
                        for (const auto& i : *it) H.issues.push_back(parseIssue(i)); }
                    else { H.milestones.clear();
                        for (const auto& m : *it) H.milestones.push_back(parseMilestone(m)); }
                }
            } else {
                H.planErr = h;
            }
        });
    };
    call("task", 0);
    call("issue", 1);
    call("milestone", 2);
}

void plmEnsureSettings(AppState& st) {
    // Settings and Team are slices of the same status response. The Team fetch
    // fills both, preserving its 60-second advisory-lock refresh.
    if (g_plmHub.setGen != g_plmHub.generation) plmEnsureTeam(st);
}

namespace {
void ensureGitHistory(AppState& st) {
    auto& H = g_plmHub;
    if (H.gitLoading || H.gitGen == H.generation) return;
    H.gitLoading = true;
    H.gitGen = H.generation;
    H.gitPending = 2;
    const std::string proj = st.plmProjectPath();

    // git status — branch, ahead/behind, changed files, is-repo/missing state.
    st.rpc.call("git_status", pathParam(st), [proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        if (!finishGitFetch(false, proj, st)) return;
        std::string h;
        if (plmOk(r, h)) {
            H.gitIsRepo = true; H.gitMissing = false; H.gitErr.clear();
            H.gitBranch   = getStr(r.result, "branch");
            H.gitUpstream = getStr(r.result, "upstream");
            H.gitAhead    = r.result.value("ahead", 0);
            H.gitBehind   = r.result.value("behind", 0);
            H.gitClean    = r.result.value("clean", true);
            H.gitFiles.clear();
            if (auto f = r.result.find("files"); f != r.result.end() && f->is_array())
                for (const auto& row : *f) H.gitFiles.push_back(parseGitFile(row));
        } else {
            std::string reason = plmReason(r);
            H.gitMissing = (reason == "git_missing");
            H.gitIsRepo  = false;
            H.gitErr     = h;
        }
    });

    st.rpc.call("git_log", [&]{ nlohmann::json p = pathParam(st); p["limit"] = 60; return p; }(),
                [proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub; std::string h;
        if (!finishGitFetch(false, proj, st)) return;
        if (!plmOk(r, h)) return;
        H.gitLog.clear();
        if (auto c = r.result.find("commits"); c != r.result.end() && c->is_array())
            for (const auto& row : *c) H.gitLog.push_back(parseGitCommit(row));
        H.gitTotalCommits = r.result.value("total_commits", 0);
        H.gitCommits24h   = r.result.value("commits_24h", 0);
    });
}
} // namespace

void plmEnsureGit(AppState& st, bool details) {
    ensureGitHistory(st);
    auto& H = g_plmHub;
    if (!details || H.gitDetailsLoading || H.gitDetailsGen == H.generation) return;
    H.gitDetailsLoading = true;
    H.gitDetailsGen = H.generation;
    H.gitDetailsPending = 7;
    const std::string proj = st.plmProjectPath();

    st.rpc.call("git_branches", pathParam(st), [proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub; std::string h;
        if (!finishGitFetch(true, proj, st)) return;
        if (!plmOk(r, h)) return;
        H.gitBranches.clear();
        if (auto b = r.result.find("branches"); b != r.result.end() && b->is_array())
            for (const auto& row : *b) {
                PlmGitBranchRow br;
                br.name    = getStr(row, "name");
                br.current = row.value("current", false);
                br.remote  = row.value("remote", false);
                H.gitBranches.push_back(br);
            }
    });

    st.rpc.call("git_remotes", pathParam(st), [proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub; std::string h;
        if (!finishGitFetch(true, proj, st)) return;
        if (!plmOk(r, h)) return;
        H.gitRemotes.clear();
        if (auto rm = r.result.find("remotes"); rm != r.result.end() && rm->is_array())
            for (const auto& row : *rm) {
                PlmGitRemoteRow re;
                re.name = getStr(row, "name");
                re.url  = getStr(row, "url");
                H.gitRemotes.push_back(re);
            }
    });

    st.rpc.call("git_tree", pathParam(st), [proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub; std::string h;
        if (!finishGitFetch(true, proj, st)) return;
        if (!plmOk(r, h)) return;
        H.gitTree.clear();
        ++H.gitTreeRevision;
        if (auto f = r.result.find("files"); f != r.result.end() && f->is_array())
            for (const auto& row : *f) if (row.is_string()) H.gitTree.push_back(row.get<std::string>());
    });

    // GitHub side (gh) — auth, repo, PRs, issues. All degrade quietly.
    st.rpc.call("git_gh_auth_status", pathParam(st), [proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub; std::string h;
        if (!finishGitFetch(true, proj, st)) return;
        if (!plmOk(r, h)) { H.ghAuthed = false; return; }
        H.ghAuthed = r.result.value("authed", false);
        H.ghUser   = getStr(r.result, "user");
    });

    st.rpc.call("git_repo_info", pathParam(st), [proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub; std::string h;
        if (!finishGitFetch(true, proj, st)) return;
        if (!plmOk(r, h)) { H.ghRepoName.clear(); return; }
        H.ghRepoName  = getStr(r.result, "name");
        H.ghRepoOwner = getStr(r.result, "owner");
        H.ghRepoVis   = getStr(r.result, "visibility");
        H.ghRepoUrl   = getStr(r.result, "url");
    });

    st.rpc.call("git_pr_list", pathParam(st), [proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub; std::string h;
        if (!finishGitFetch(true, proj, st)) return;
        if (!plmOk(r, h)) { H.gitPrs.clear(); return; }
        H.gitPrs.clear();
        if (auto p = r.result.find("prs"); p != r.result.end() && p->is_array())
            for (const auto& row : *p) H.gitPrs.push_back(parseGitRef(row));
    });

    st.rpc.call("git_issue_list", pathParam(st), [proj, &st](const core::RpcResult& r) {
        auto& H = g_plmHub; std::string h;
        if (!finishGitFetch(true, proj, st)) return;
        if (!plmOk(r, h)) { H.gitIssues.clear(); return; }
        H.gitIssues.clear();
        if (auto i = r.result.find("issues"); i != r.result.end() && i->is_array())
            for (const auto& row : *i) H.gitIssues.push_back(parseGitRef(row));
    });
}

void plmEnsureTeam(AppState& st) {
    auto& H = g_plmHub;
    if (H.teamLoading) return;
    // Locks change on OTHER machines without any local mutation, so besides the
    // generation the cache also ages out on a slow poll while a consumer (Team
    // page, quickbar presence chip) keeps asking every frame.
    const bool stale = (H.teamGen != H.generation) ||
                       (ImGui::GetTime() - H.teamFetchedAt > 60.0);
    if (!stale) return;
    H.teamLoading = true;
    H.setLoading = true;
    const int gen = H.generation;
    st.rpc.call("plm_status", pathParam(st), [gen](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.teamLoading = false;
        H.setLoading = false;
        if (gen != H.generation) return;
        H.setGen = gen;
        H.teamGen = gen;
        H.teamFetchedAt = ImGui::GetTime();
        std::string hint;
        if (!plmOk(r, hint)) {
            H.teamErr = plmTeamFriendlyError(plmReason(r), hint);
            H.setErr = hint;
            return;
        }
        H.teamErr.clear();
        H.setErr.clear();
        H.partPrefix = getStr(r.result, "part_number_prefix");
        H.aiMode = getStr(r.result, "ai_mode");
        if (auto it = r.result.find("auto_commit");
            it != r.result.end() && it->is_boolean())
            H.autoCommit = it->get<bool>();
        H.remotes.clear();
        H.locks.clear();
        if (auto rs = r.result.find("remotes"); rs != r.result.end() && rs->is_array())
            for (const auto& x : *rs)
                if (x.is_object()) H.remotes.push_back(parseRemote(x));
        if (auto ls = r.result.find("locks"); ls != r.result.end() && ls->is_array())
            for (const auto& x : *ls)
                if (x.is_object()) H.locks.push_back(parseLock(x));
    });
}

// ---- live co-editing (plm-server profiles — contracts/plm_live.md) --------------
//
// The GUI holds at most ONE live item session: the active document's. Joining
// binds the already-open mirror doc; ordinary doc_apply_ops on a joined doc are
// routed through plm_live_propose by WorkerClient (services/worker), so nothing
// here sends ops. Incoming commits are applied by the Python live manager as one
// whole doc_apply_ops and reach the viewport through the existing hostd
// doc.changed pipeline — this file only consumes COMPLETE poll/presence
// envelopes for status and never patches a tree (no-torn-preview rule).

namespace {

constexpr double kLivePollEveryS     = 1.0;   // bounded event/status drain
constexpr double kLivePresenceEveryS = 2.0;   // bounded best-effort presence checks
constexpr double kLivePresenceIdleS  = 20.0;  // unchanged-payload heartbeat
constexpr size_t kLiveMaxPeers       = 64;    // roster bound (server caps at 256)

nlohmann::json liveParams(const PlmLiveState& L) {
    nlohmann::json p;
    p["path"]      = L.projectDir;
    p["remote_id"] = L.remoteId;
    p["item_id"]   = L.itemId;
    return p;
}

// Session-ending reasons: the client object is gone server-side — joined state
// would be a lie. Transient transport trouble is NOT in this set (poll keeps the
// session and reports connected=false honestly).
bool liveFatalReason(const std::string& reason) {
    return reason == "not_joined" || reason == "left" ||
           reason == "wrong_session" || reason == "wrong_participant" ||
           reason == "join_failed";
}

// Fold one participant identity into the peer roster (union, keyed by id; this
// seat is excluded). Accepts both roster rows ({id, display, …}) and presence
// broadcast rows ({participant: {…}, cursor?, selection?, viewport?}).
void liveFoldPeer(const nlohmann::json& row) {
    if (!row.is_object()) return;
    const nlohmann::json* part = &row;
    if (auto p = row.find("participant"); p != row.end() && p->is_object())
        part = &*p;
    auto& L = g_plmHub.live;
    const std::string id = getStr(*part, "id");
    if (id.empty() || id == L.selfId) return;
    const std::string display = getStr(*part, "display");
    for (auto& peer : L.peers)
        if (peer.id == id) {
            if (!display.empty()) peer.display = display;
            return;
        }
    if (L.peers.size() >= kLiveMaxPeers) return;
    L.peers.push_back({id, display.empty() ? id : display});
}

int liveTabOf(const AppState& st, const std::string& docId) {
    for (int i = 0; i < (int)st.docTabs.size(); ++i)
        if (!docId.empty() && st.docTabs[i].docId == docId) return i;
    return -1;
}

// Nothing in this window would be lost with the tab. `sharedCopy`: the document is an
// earlier copy of the session's own design, whose edits all went through the server.
bool liveTabUntouched(AppState& st, const std::string& docId, bool sharedCopy) {
    const int i = liveTabOf(st, docId);
    if (i < 0) return false;
    const auto& t = st.docTabs[i];
    if ((t.dirty && !sharedCopy) || t.diskConflict || st.hasPendingHumanMutations(docId) ||
        (st.sketch3dMode && st.sketch3dMode->active()) ||
        (t.session && ((t.session->sketch && t.session->sketch->active()) ||
                       (t.session->pm && t.session->pm->active()))))
        return false;
    for (const auto& d : st.docTabs)
        if (d.kind == AppState::DocTab::TabKind::Drawing && d.sourceDocId == docId) return false;
    return true;
}

void liveKeptOwnCopy(AppState& st, const std::string& why, bool sharedCopy) {
    std::string text;
    if (sharedCopy)
        text = "The shared design was reloaded. The copy you had open may hold changes of its "
               "own, so it is still open in its own tab.";
    else if (why == "unsaved")
        text = "Your own copy has unsaved changes that are not part of the shared session. "
               "It is still open in its own tab.";
    else if (why == "extra_content")
        text = "Your own copy has drawings, studies or other content that is not part of the "
               "shared session. It is still open in its own tab.";
    else if (why == "file_changed")
        text = "Your file changed on disk after you opened it. Your own copy is still open in "
               "its own tab.";
    else if (why == "in_use")
        text = "Your own copy is also in use elsewhere, for example by the copilot. It is still "
               "open in its own tab.";
    else
        text = "Your own copy could not be checked for unsaved changes. It is still open in "
               "its own tab.";
    st.addLog("[live] own copy kept (" + why + ")");
    st.toast(ui::ToastLevel::Warn, text);
}

// The shared design has its own tab now. Close the document it replaced, but only when the
// engine and this window both say that nothing would be lost. Every other answer, and none
// at all, leaves that document and its tab as they are.
void liveSettleReplaced(AppState& st, const nlohmann::json& replaced,
                        const std::string& sharedId, bool sharedCopy) {
    if (!replaced.is_object()) return;
    const std::string ownId = getStr(replaced, "doc_id");
    if (liveTabOf(st, ownId) < 0) return;
    const std::string state = getStr(replaced, "state");
    if (state != "clean") { liveKeptOwnCopy(st, state, sharedCopy); return; }
    const auto session = st.docTabs[liveTabOf(st, ownId)].session;
    if ((session && session->sim && !session->sim->flushPendingEdits(st, ownId)) ||
        !liveTabUntouched(st, ownId, sharedCopy)) {
        liveKeptOwnCopy(st, "unsaved", sharedCopy);
        return;
    }
    const long long revision = replaced.value("revision", -1LL);
    const long long metadata = replaced.value("metadata_revision", -1LL);
    st.rpc.callPrimary("doc_list", nlohmann::json::object(),
                       [&st, ownId, sharedId, sharedCopy, revision, metadata](const core::RpcResult& r) {
        if (liveTabOf(st, ownId) < 0) return;   // the user closed it meanwhile
        const nlohmann::json* row = nullptr;
        if (r.ok && r.result.is_object() && r.result.contains("docs") && r.result["docs"].is_array())
            for (const auto& d : r.result["docs"])
                if (d.is_object() && getStr(d, "doc_id") == ownId) row = &d;
        if (!row || row->value("busy", false)) { liveKeptOwnCopy(st, "unknown", sharedCopy); return; }
        if (row->value("revision", -2LL) != revision || row->value("human_dirty", true) ||
            row->value("metadata_revision", -2LL) != metadata ||
            !liveTabUntouched(st, ownId, sharedCopy)) {
            liveKeptOwnCopy(st, "unsaved", sharedCopy);
            return;
        }
        st.rpc.callPrimary("doc_close", {{"doc_id", ownId}},
                           [&st, ownId, sharedId, sharedCopy](const core::RpcResult& closed) {
            const bool answered = closed.ok && closed.result.is_object() &&
                                  closed.result.contains("detached") &&
                                  closed.result["detached"].is_boolean();
            const int own = liveTabOf(st, ownId);
            if (own < 0) return;
            if (!answered || closed.result["detached"].get<bool>()) {
                // The document is still open for somebody else, and the refused close let go
                // of this window's hold on it.
                st.rpc.callPrimary("attach_doc", {{"doc_id", ownId}, {"mode", "rw"}},
                                   [&st, ownId](const core::RpcResult& a) {
                    if (!a.ok) st.addLog("[live] reattach failed for " + ownId + ": " + a.err);
                }, 10000);
                liveKeptOwnCopy(st, answered ? "in_use" : "unknown", sharedCopy);
                return;
            }
            const std::string path = st.docTabs[own].path;
            const std::string takenOver = st.docTabs[own].takenOverStamp;
            st.closeDocTab(own, /*detachOnly=*/false, /*engineClosed=*/true);
            const int shared = liveTabOf(st, sharedId);
            if (shared < 0 || path.empty() || !st.docTabs[shared].path.empty()) return;
            st.docTabs[shared].path = path;
            st.docTabs[shared].takenOverStamp = takenOver.empty() ? fileStampText(path) : takenOver;
            featureTreeSetSavedPath(st, sharedId, path);
            if (!sharedCopy)
                st.toast(ui::ToastLevel::Info,
                         "This tab now shows the shared design. Your file keeps your earlier "
                         "version until you save.");
        });
    }, 30000);
}

}  // namespace

bool plmLiveActive(AppState& st) {
    const auto& L = g_plmHub.live;
    return L.joined && st.isActiveMirrorDoc() && st.docMirror.docId() == L.docId;
}

void plmLiveJoin(AppState& st, const PlmRemoteRow& rm, const std::string& itemId) {
    auto& L = g_plmHub.live;
    if (L.joining || L.leaving || L.joined) return;   // one session at a time
    const std::string proj = st.plmProjectPath();
    if (proj.empty() || itemId.empty()) return;
    // The document on screen now. The reply may take a minute, and the user may be on
    // another tab by then, so everything below refers to this id and never to "the active".
    const std::string sentDocId = st.isActiveMirrorDoc() ? st.docMirror.docId() : std::string();
    L = PlmLiveState{};
    L.joining     = true;
    L.projectDir  = proj;
    L.remoteId    = rm.id;
    L.remoteName  = rm.name.empty() ? rm.id : rm.name;
    L.itemId      = itemId;
    L.selfId      = rm.identityUserId;
    L.selfDisplay = rm.identityDisplay;
    nlohmann::json p = liveParams(L);
    if (!sentDocId.empty()) p["local_doc_id"] = sentDocId;
    st.rpc.call("plm_live_join", p, [&st, sentDocId](const core::RpcResult& r) {
        auto& L = g_plmHub.live;
        std::string hint;
        if (!plmOk(r, hint)) {
            L.joining = false;
            L.err    = plmTeamFriendlyError(plmReason(r), hint);
            L.joined = false;
            st.toast(ui::ToastLevel::Error, "Couldn't join live editing: " + L.err);
            return;
        }
        // The manager fills the participant it actually joined as (profile
        // identity when we sent none) — that id keys the peer-roster exclusion.
        if (auto me = r.result.find("participant"); me != r.result.end() && me->is_object()) {
            L.selfId      = getStr(*me, "id");
            L.selfDisplay = getStr(*me, "display");
        }
        const std::string newDocId = getStr(r.result, "local_doc_id");
        auto joined = [&st, sentDocId, newDocId, result = r.result]() {
            auto& L = g_plmHub.live;
            L.joining   = false;
            L.docId     = newDocId.empty() ? sentDocId : newDocId;
            L.sessionId = getStr(result, "session_id");
            if (auto s = result.find("head_seq"); s != result.end() && s->is_number())
                L.lastSeq = s->get<long long>();
            else if (auto ls = result.find("last_seq"); ls != result.end() && ls->is_number())
                L.lastSeq = ls->get<long long>();
            L.peers.clear();
            if (auto ps = result.find("participants"); ps != result.end() && ps->is_array())
                for (const auto& row : *ps) liveFoldPeer(row);
            L.err.clear();
            L.joined    = true;
            L.connected = true;
            st.toast(ui::ToastLevel::Success,
                     L.peers.empty()
                         ? std::string("Live editing on — teammates joining this "
                                       "design will appear here")
                         : "Live editing on — everyone sees one design");
        };
        if (newDocId.empty() || newDocId == sentDocId) { joined(); return; }
        // The server's design differs from this copy, so it arrived as a document of its own.
        // It gets its tab BEFORE joined state shows, and before anything happens to this copy.
        auto o = r.result.find("open_response");
        featureTreeAdoptOpened(st, o != r.result.end() ? *o : nlohmann::json::object(), sentDocId,
                               [&st, newDocId, joined, result = r.result](const std::string& err) {
            auto& L = g_plmHub.live;
            if (!err.empty()) {
                // The server-side session exists but this window cannot show it: leave it
                // quietly. The user's own document was not touched.
                st.addLog("[live] the shared design could not be shown: " + err);
                st.rpc.call("plm_live_leave", liveParams(L),
                            [](const core::RpcResult&) {}, 30000);
                L = PlmLiveState{};
                L.err = "The live design could not be opened on this machine.";
                st.toast(ui::ToastLevel::Error, "Couldn't join live editing: " + L.err);
                return;
            }
            joined();
            if (auto old = result.find("replaced"); old != result.end())
                liveSettleReplaced(st, *old, newDocId, /*sharedCopy=*/false);
        });
    }, 60000);
}

void plmLiveLeave(AppState& st) {
    auto& L = g_plmHub.live;
    if (L.leaving || !L.joined) return;
    L.leaving = true;
    st.rpc.call("plm_live_leave", liveParams(L), [&st](const core::RpcResult& r) {
        // The manager forgets the session on leave even on an error path, so the
        // local state is gone either way; only the wording differs.
        std::string hint;
        const bool ok = plmOk(r, hint);
        g_plmHub.live = PlmLiveState{};
        if (ok)
            st.toast(ui::ToastLevel::Info, "Left live editing");
        else
            st.toast(ui::ToastLevel::Warn,
                     "Left live editing — the server may not have heard (" +
                         plmTeamFriendlyError(plmReason(r), hint) + ")");
    }, 30000);
}

void plmLiveTick(AppState& st) {
    auto& L = g_plmHub.live;
    if (!L.joined || L.leaving) return;
    // The session follows one project; switching projects leaves it honestly.
    if (st.plmProjectPath() != L.projectDir) {
        plmLiveLeave(st);
        return;
    }
    const double now = ImGui::GetTime();

    // Bounded event/status poll. Complete envelopes only: a commit's geometry
    // reaches the viewport through hostd doc.changed; the poll carries seq /
    // connection honesty plus whole snapshot events (which may swap the local doc).
    if (!L.pollInFlight && now - L.lastPollAt >= kLivePollEveryS) {
        L.pollInFlight = true;
        L.lastPollAt = now;
        nlohmann::json p = liveParams(L);
        p["limit"] = 64;
        st.rpc.call("plm_live_poll", p, [&st](const core::RpcResult& r) {
            auto& L = g_plmHub.live;
            L.pollInFlight = false;
            if (!L.joined) return;   // left while the poll was in flight
            std::string hint;
            if (!plmOk(r, hint)) {
                const std::string reason = plmReason(r);
                if (liveFatalReason(reason)) {
                    g_plmHub.live = PlmLiveState{};
                    g_plmHub.live.err = "The live session ended. Join again to "
                                        "keep co-editing.";
                    st.toast(ui::ToastLevel::Warn, g_plmHub.live.err);
                } else {
                    L.connected = false;   // honest reconnect state, session kept
                    L.err = plmTeamFriendlyError(reason, hint);
                }
                return;
            }
            L.err.clear();
            L.connected = r.result.value("connected", false);
            if (auto s = r.result.find("last_seq"); s != r.result.end() && s->is_number())
                L.lastSeq = s->get<long long>();
            // A mid-session authoritative snapshot may have materialized REPLACEMENT local
            // docs. Show the newest one, and settle every document replaced on the way.
            std::string newest;
            nlohmann::json response;
            std::vector<nlohmann::json> replaced;
            if (auto ev = r.result.find("events"); ev != r.result.end() && ev->is_array())
                for (const auto& e : *ev) {
                    if (!e.is_object() || getStr(e, "type") != "snapshot") continue;
                    const std::string nd = getStr(e, "local_doc_id");
                    const auto o = e.find("open_response");
                    if (nd.empty() || nd == L.docId || o == e.end() || !o->is_object()) continue;
                    newest = nd;
                    response = *o;
                    if (const auto old = e.find("replaced"); old != e.end()) replaced.push_back(*old);
                }
            if (newest.empty()) return;
            L.pollInFlight = true;   // the next poll waits until this one is on screen
            featureTreeAdoptOpened(st, response, L.docId,
                                   [&st, newest, replaced, session = L.sessionId](const std::string& err) {
                auto& L = g_plmHub.live;
                if (!L.joined || L.sessionId != session) return;
                L.pollInFlight = false;
                if (!err.empty()) {
                    st.addLog("[live] the reloaded design could not be shown: " + err);
                    st.toast(ui::ToastLevel::Error,
                             "The shared design was reloaded but could not be shown. Leave live "
                             "editing and join again.");
                    return;
                }
                L.docId = newest;
                for (const auto& old : replaced)
                    liveSettleReplaced(st, old, newest, /*sharedCopy=*/true);
            });
        }, 30000);
    }

    // Bounded best-effort presence from available selection/viewport state.
    // Skipped while reconnecting (a presence send would park on the transport's
    // ready gate) and when the payload hasn't changed, with a slow heartbeat.
    if (L.connected && !L.presenceInFlight &&
        now - L.lastPresenceCheckAt >= kLivePresenceEveryS) {
        L.lastPresenceCheckAt = now;
        nlohmann::json sel = nlohmann::json::object();
        if (!st.selectedFeatureId.empty()) sel["feature_id"] = st.selectedFeatureId;
        // Coarse camera pose: a tenth of a degree is plenty for presence and
        // keeps the unchanged-signature dedupe effective during idle frames.
        nlohmann::json vp;
        vp["yaw"]   = std::round((double)st.yaw * 10.0) / 10.0;
        vp["pitch"] = std::round((double)st.pitch * 10.0) / 10.0;
        vp["zoom"]  = std::round((double)st.zoom * 1000.0) / 1000.0;
        vp["pan"]   = {std::round((double)st.pan[0] * 1000.0) / 1000.0,
                       std::round((double)st.pan[1] * 1000.0) / 1000.0,
                       std::round((double)st.pan[2] * 1000.0) / 1000.0};
        std::string sig = sel.dump();
        sig += '|';
        sig += vp.dump();
        if (sig != L.presenceSig || now - L.lastPresenceSentAt >= kLivePresenceIdleS) {
            L.presenceInFlight = true;
            L.lastPresenceSentAt = now;
            L.presenceSig = std::move(sig);
            nlohmann::json p = liveParams(L);
            if (!sel.empty()) p["selection"] = sel;
            p["viewport"] = vp;
            st.rpc.call("plm_live_presence", p, [](const core::RpcResult& r) {
                auto& L = g_plmHub.live;
                L.presenceInFlight = false;
                if (!L.joined) return;
                std::string hint;
                if (!plmOk(r, hint)) return;   // best-effort: presence never nags
                if (auto ps = r.result.find("participants");
                    ps != r.result.end() && ps->is_array())
                    for (const auto& row : *ps) liveFoldPeer(row);
            }, 15000);
        }
    }
}

}  // namespace ui
