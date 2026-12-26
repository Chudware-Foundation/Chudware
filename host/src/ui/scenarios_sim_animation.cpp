// CHUDWARE_SHOT=fea with CHUDWARE_SHOT_ANIMATE=<folder>: plays and exports a solved cantilever, the
// same one bent until it yields, its first vibration mode, that of the bar turning about its length, its buckling
// shape and its heating over time, through the same calls as the Animation card. The films land in the folder; a cancelled one must leave nothing there.
// CHUDWARE_SHOT_STUDY=cantilever|yielding|vibration|turning|buckling ends after that one. The capture shows its card.
#include "scenarios_internal.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

#include "../app_commands.h"
#include "../core/app_state.h"
#include "../renderer.h"
#include "sim/sim_film.h"
#include "sim_manager.h"

namespace scenario_detail {
namespace {

using namespace ui;
using simanim::Film;
using simanim::FilmOptions;
namespace fs = std::filesystem;

struct Case { const char* name; const char* command; const char* end; };
constexpr Case kCases[] = {{"cantilever", nullptr, nullptr},
                           {"yielding", "sim_new_static", "sim_load_force"},
                           {"vibration", "sim_new_modal", nullptr},
                           {"turning", "sim_new_modal", nullptr},
                           {"buckling", "sim_new_buckling", "sim_load_force"},
                           {"heating", "sim_new_thermal_fea", nullptr}};

struct Shot { const char* file; FilmFormat format; int width, height; FilmOptions::Background background; };
constexpr Shot kShots[] = {
    {".mp4", FilmFormat::Mp4, 1920, 1080, FilmOptions::Light},
    {"_dark.gif", FilmFormat::Gif, 960, 540, FilmOptions::Dark},
    {"_clear.png", FilmFormat::Png, 3840, 2160, FilmOptions::Transparent},
    {"_frames", FilmFormat::PngFolder, 1280, 720, FilmOptions::Transparent}};

struct Run {
    int which = 0, step = 0, shot = 0, wait = 0, studies = 0;
    double since = 0.0, tried = 0.0;
    bool cancelled = false;
} g;

void next(int step) { g.step = step; g.since = pipingNow(); g.wait = 6; }

void pick(AppState& st, uint32_t face, const std::string& selector, const char* command) {
    st.selection.clear();
    core::SelItem it;
    it.hit.body_id = 1;
    it.hit.kind = render::PickKind::Face;
    it.hit.topo_id = face;
    it.selector = selector;
    it.pending_resolve = false;
    st.selection.mutableItems().push_back(it);
    st.simManager->handleCommand(st, command);
    st.selection.clear();
}

}  // namespace

bool simAnimationShot(AppState& st, const char* folder, uint32_t fixedFace, const std::string& fixed,
                      uint32_t freeFace, const std::string& free, std::string& why) {
    if (g.since == 0.0) next(4);  // the cantilever is solved already
    if (g.wait > 0) { --g.wait; return false; }
    SimManager& sm = *st.simManager;
    const Case& now = kCases[g.which];
    const fs::path dir = fs::u8path(folder);
    const auto stop = [&](const std::string& text) { why = std::string(now.name) + ": " + text; return true; };
    if (pipingNow() - g.since > 300.0) return stop("stuck at step " + std::to_string(g.step) + " (" + st.status + ")");
    const auto context = commandContext(st);
    const bool ready = !st.rpc.busy() && !context.studyListPending && !context.simCreationPending &&
                       context.studyFactsCurrent && !sm.runUi().running;
    switch (g.step) {
        case 0:  // the next study
            if (!ready) break;
            g.studies = sm.studyCount();
            sm.handleCommand(st, now.command);
            next(1);
            break;
        case 1: {
            if (!ready || sm.studyCount() != g.studies + 1) break;
            if (now.end || std::string(now.command) == "sim_new_modal") {
                sm.configureActive(st, 0.3f, "steel_1018");
                next(2);
                break;
            }
            auto study = sm.activeStudyDefinition();
            study["material"] = {{"k_w_mk", 50.0}, {"cp_j_kgk", 480.0}, {"density_g_cm3", 7.85}};
            study["transient"] = {{"t_end_s", 60.0}, {"dt_s", 0.5}, {"t_init_c", 20.0}};
            study["loads"] = nlohmann::json::array({{{"faces", {nlohmann::json::parse(free)}},
                                                     {"type", "flux"}, {"magnitude", 50000.0}}});
            study["fixtures"] = nlohmann::json::array();
            study["fineness"] = 0.3;
            std::string error;
            if (!sm.configureActiveStudy(st, study, error)) { st.status = error; break; }
            next(3);
            break;
        }
        case 2:
            if (!ready) break;
            pick(st, fixedFace, fixed, "sim_fixture");
            if (now.end) pick(st, freeFace, free, now.end);
            next(now.end || std::string(now.name) == "turning" ? 9 : 3);
            break;
        case 9: {
            if (!ready) break;
            auto study = sm.activeStudyDefinition();
            if (std::string(now.name) == "yielding") {  // bend it past its yield stress
                study["material"] = {{"name", "Test steel"}, {"E_mpa", 210000.0}, {"nu", 0.3},
                                     {"density_g_cm3", 7.85}, {"yield_mpa", 250.0},
                                     {"plasticity", {{"enabled", true}}}};
                study["loads"][0]["vector"] = {0.0, 0.0, -340.0};
            } else if (std::string(now.name) == "turning") {
                study["rotation"] = {{"axis", {1, 0, 0}}, {"at", {0, 0, 0}}, {"rpm", 15000}};
            } else {  // press on the end, along the bar
                study["loads"][0]["vector"] = {-100.0, 0.0, 0.0};
            }
            std::string error;
            if (!sm.configureActiveStudy(st, study, error)) { st.status = error; break; }
            next(3);
            break;
        }
        case 3:  // solve it
            if (sm.runUi().running) { next(4); break; }
            if (!ready || pipingNow() - g.tried < 1.0) break;
            g.tried = pipingNow();
            sm.handleCommand(st, "sim_run");
            break;
        case 4: {  // play, and look at half of the load
            if (sm.runUi().running) break;
            if (!sm.animation().play()) {
                if (pipingNow() - g.tried > 2.0) {
                    g.tried = pipingNow();
                    sm.handleCommand(st, "sim_results");
                }
                break;
            }
            next(5);
            break;
        }
        case 5: {
            if (!sm.animation().active()) return stop("the animation did not start");
            sm.animation().seek(0.25);
            next(6);
            break;
        }
        case 6: {
            if (g.which == 0) {
                const float drawn = st.renderer->drawnDeformScale(), full = st.renderer->deformScale();
                if (full <= 0.0f || std::fabs(drawn / full - 0.5f) > 1e-3f ||
                    std::fabs(st.renderer->valuePhase() - 0.5f) > 1e-3f)
                    return stop("a quarter into the film is not half of the load");
            }
            fs::create_directories(dir);
            Film film;
            if (!sm.resultFilm(st, film)) return stop("nothing to export");
            if ((film.always.rfind("Illustration", 0) == 0) != (std::string(now.name) == "yielding"))
                return stop("only the yielded result must say that it is an illustration");
            if (film.clip.circles != (std::string(now.name) == "turning"))
                return stop("only the points of the turning bar must run in ellipses");
            const Shot& shot = kShots[g.shot];
            FilmOptions options;
            options.format = shot.format;
            options.width = shot.width;
            options.height = shot.height;
            options.background = shot.background;
            options.fps = shot.format == FilmFormat::Mp4 ? 30 : shot.format == FilmFormat::Gif ? 20 : 5;
            options.seconds = film.seconds;
            std::string error;
            const bool cancelling = g.which == 0 && !g.cancelled;
            if (!simanim::startFilm(st, film, options,
                                    (dir / (std::string(cancelling ? "cancelled" : now.name) + shot.file)).u8string(),
                                    error))
                return stop(std::string(shot.file) + ": " + error);
            next(cancelling ? 7 : 8);
            break;
        }
        case 7:  // the first export is cancelled in the middle and must leave nothing
            if (simanim::filmRunning()) {
                simanim::cancelFilm();
                break;
            }
            for (const auto& entry : fs::directory_iterator(dir))
                if (entry.path().filename().u8string().rfind("cancelled", 0) == 0)
                    return stop("the cancelled export left " + entry.path().filename().u8string());
            g.cancelled = true;
            next(6);
            break;
        case 8: {
            if (simanim::filmRunning()) break;
            const fs::path made = dir / (std::string(now.name) + kShots[g.shot].file);
            if (!fs::exists(made)) return stop("no " + made.filename().u8string());
            std::printf("fea: animation %s (%.1f s)\n", made.filename().u8string().c_str(), pipingNow() - g.since);
            std::fflush(stdout);
            next(6);
            if (++g.shot < (int)std::size(kShots)) break;
            g.shot = 0;
            const char* last = std::getenv("CHUDWARE_SHOT_STUDY");
            if (++g.which == (int)std::size(kCases) || (last && std::string(last) == now.name)) {
                sm.animation().seek(0.35);
                return true;
            }
            sm.animation().stop();
            next(0);
            break;
        }
    }
    return false;
}

}  // namespace scenario_detail
