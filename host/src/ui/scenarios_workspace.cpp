#include "scenarios_internal.h"
#include "scenarios.h"
#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "../core/sim_client.h"
#include "../renderer.h"
#include "../render/splat_renderer.h"
#include "camera_anim.h"
#include "anim.h"
#include "evaluate_dialogs.h"
#include "drawing_panel.h"
#include "property_manager.h"
#include "onboarding.h"
#include "tour.h"
#include "sim/sim_film.h"
#include "sim_manager.h"
#include "sim_topology.h"
#include "sketch_mode.h"
#include "sketch3d_mode.h"
#include "viewport_panel.h"
#include "layout.h"
#include "settings_modal.h"
#include "copilot/copilot_internal.h"
#include "../render/id_pass.h"
#include "firmware/fw_workspace.h"

#include "gl_compat.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include "stb_image_write.h"
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace ui {

using namespace scenario_detail;

// First-run onboarding visual proof. The wizard is forced open through the public scenario seam, so a
// developer's existing onboarding.completed_version can never turn this into a false-positive
// capture of the normal workspace.
void ScenarioRunner::runOnboarding(AppState& st) {
    if (!obInit) {
        obInit = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        obWant = st.shot && mode && std::strcmp(mode, "onboarding") == 0;
    }
    if (!obWant || obDone || st.frame < 3) return;
    if (!obDirReady) {
        obDirReady = true;
        const char* repo = std::getenv("CHUDWARE_REPO");
        const std::string base = repo ? repo : ".";
        obSavePath = base + "/scratch/onboarding_shots";
        std::error_code ec;
        std::filesystem::create_directories(obSavePath, ec);
    }
    if (!obCapture.empty()) return;
    if (obSettle > 0) {
        // Reassert while settling. The first popup submission can coincide with startup popup
        // bookkeeping; repeatedly forcing the wizard open guarantees capture never races that frame.
        forceOnboardingForScenario();
        --obSettle;
        return;
    }
    if (obPhase == 0) {
        forceOnboardingForScenario();
        obSettle = 8;
        ++obPhase;
        return;
    }
    if (obPhase == 1) {
        obCapture = obSavePath + "/onboarding_01_setup.png";
        ++obPhase;
        return;
    }

    if (const char* verify = std::getenv("CHUDWARE_ONBOARDING_VERIFY_MERGE");
        verify && verify[0] && verify[0] != '0') {
        const bool ok = persistOnboardingCompletion();
        std::printf("onboarding: merge persistence %s via %s\n",
                    ok ? "PASS" : "FAILED", configPath().c_str());
        std::fflush(stdout);
    }
    obDone = true;
    std::printf("onboarding: scenario complete\n");
    std::fflush(stdout);
}

// Guided tour visual proof: every step is opened through the public seam (the tour never opens
// by itself under CHUDWARE_SHOT) and captured once its spotlight has settled.
void ScenarioRunner::runStartupTour(AppState& st) {
    if (!stInit) {
        stInit = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        stWant = st.shot && mode && std::strcmp(mode, "startup_tour") == 0;
        if (stWant) {
            const char* repo = std::getenv("CHUDWARE_REPO");
            stSavePath = std::string(repo ? repo : ".") + "/scratch/startup_tour_shots";
            std::error_code ec;
            std::filesystem::create_directories(stSavePath, ec);
        }
    }
    if (!stWant || stDone) return;
    // The tour picks each step's workspace, Model included; the generic shot pin would put a
    // previous step's workspace back.
    st.shotWorkspacePin = -1;
    if (st.frame < 3 || !stCapture.empty()) return;
    if (stSettle > 0) {
        // Wait out the workspace switch and the spotlight glide, then capture.
        if (--stSettle == 0) {
            char name[64];
            std::snprintf(name, sizeof(name), "/startup_tour_%02d.png", stStep + 1);
            stCapture = stSavePath + name;
            ++stStep;
        }
        return;
    }
    if (stStep >= startupTourStepCount()) {
        stDone = true;
        std::printf("startup_tour: scenario complete\n");
        std::fflush(stdout);
        return;
    }
    startStartupTour(stStep);
    stSettle = 40;
}

// Icon pipeline (CHUDWARE_SHOT=iconpipe). Recipe-driven clean-viewport icon generator: reads a
// JSON recipe list from CHUDWARE_ICON_RECIPES { out_dir?, px?, recipes:[{name,yaw,pitch,ops:[...]}] }
// and, one recipe per pass, builds the demo part (newPart + applyOps — the SAME engine contract the
// other scenarios use) then renders it through the renderer's transparent thumbnail path (no chrome,
// no gizmo, no datum planes, alpha=0 background) at the recipe camera, writing out_dir/<name>.png.
// The capture is a thumbnail-FBO readback (NOT the backbuffer), so it is independent of window size
// and free of UI. Doubles as a smoke test that each tool's op actually runs on the engine.
void ScenarioRunner::runIconPipe(AppState& st) {
    if (!ipInit) {
        ipInit = true;
        const char* sm = std::getenv("CHUDWARE_SHOT");
        ipWant = st.wantIconPipe && sm && std::strcmp(sm, "iconpipe") == 0;
        if (ipWant) {
            const char* repo = std::getenv("CHUDWARE_REPO");
            std::string base = repo ? std::string(repo) : std::string(".");
            ipOutDir = base + "/scratch/icon_render";
            const char* rp = std::getenv("CHUDWARE_ICON_RECIPES");
            if (rp) {
                try {
                    std::ifstream f(rp);
                    nlohmann::json j; f >> j;
                    if (j.contains("out_dir") && j["out_dir"].is_string())
                        ipOutDir = j["out_dir"].get<std::string>();
                    if (j.contains("px") && j["px"].is_number())
                        ipPx = j["px"].get<int>();
                    if (j.contains("recipes") && j["recipes"].is_array())
                        for (auto& r : j["recipes"]) ipRecipes.push_back(r);
                } catch (const std::exception& e) {
                    std::printf("iconpipe: FAILED to parse recipes '%s': %s\n", rp, e.what());
                    std::fflush(stdout);
                }
            } else {
                std::printf("iconpipe: CHUDWARE_ICON_RECIPES not set — nothing to render\n");
                std::fflush(stdout);
            }
            std::error_code ec; std::filesystem::create_directories(ipOutDir, ec);
            std::printf("iconpipe: %zu recipes px=%d out=%s\n", ipRecipes.size(), ipPx,
                        ipOutDir.c_str());
            std::fflush(stdout);
        }
    }
    if (!(ipWant && st.workerStarted && !st.iconPipeShotDone)) return;

    // Drain EVERY recipe in this single tick. Everything on the recipe path is synchronous on this
    // thread (applyOps -> in-process libchudware; loadDocMesh -> AICM parse + setMeshes GL upload;
    // renderThumbnail -> immediate FBO draw; readThumbnailRGBA -> glReadPixels), so no settle
    // frames or per-frame stepping are needed. This matters headless: full GUI frames are
    // pathologically slow on an unattended desktop (the compositor can starve a hidden/occluded
    // window's presents for ~a minute per swap), so one-tick draining is the difference between
    // seconds and half an hour. The other scenarios step per-frame because they capture the
    // BACKBUFFER (needs presented frames); this one never does.
    for (ipIndex = 0; ipIndex < (int)ipRecipes.size(); ++ipIndex) {
        const nlohmann::json& r = ipRecipes[ipIndex];
        const std::string name = r.value("name", std::string("icon_") + std::to_string(ipIndex));

        // Build the demo part for this recipe from its ordered "steps". Each step is either
        // a raw op (applied verbatim) or a {feature, selrefs} pair whose edge/face references are
        // resolved at runtime from the built geometry (dress-up ops like fillet/chamfer/shell need
        // real topo picks — a static recipe can't hardcode them). Reuses the m1/multidoc resolvePick
        // selector patterns so the recipe table stays pure data (owned by scripts/icon_pipeline.py).
        std::string err;
        if (!st.docMirror.newPart(st.worker, err)) {
            std::printf("iconpipe[%s]: new_part FAILED: %s\n", name.c_str(), err.c_str());
            std::fflush(stdout);
            continue;  // skip this recipe, keep going
        }
        // Resolve a named selector to a JSON array of pick objects (edges/faces).
        auto resolveSel = [&](const std::string& sel, int n) -> nlohmann::json {
            nlohmann::json out = nlohmann::json::array();
            if (sel == "vertical_edges" || sel == "all_edges") {
                for (int tid = 1; tid <= 12 && (int)out.size() < n; ++tid) {
                    std::string se;
                    std::string s = st.docMirror.resolvePick(st.worker, 1, "edge", tid, se);
                    if (s.empty()) continue;
                    try {
                        nlohmann::json o = nlohmann::json::parse(s);
                        if (sel == "all_edges") { out.push_back(o); continue; }
                        if (o.contains("axis") && o["axis"].is_array() && o["axis"].size() == 3 &&
                            std::fabs(o["axis"][2].get<double>()) > 0.9)
                            out.push_back(o);
                    } catch (...) {}
                }
            } else if (sel == "top_face") {  // face with the highest centroid Z (m1's topFace)
                nlohmann::json best; double bestZ = -1e30;
                for (int tid = 1; tid <= 40; ++tid) {
                    std::string se;
                    std::string s = st.docMirror.resolvePick(st.worker, 1, "face", tid, se);
                    if (s.empty()) break;
                    try {
                        nlohmann::json o = nlohmann::json::parse(s);
                        if (!o.contains("centroid")) continue;
                        double z = o["centroid"][2].get<double>();
                        if (z > bestZ) { bestZ = z; best = o; }
                    } catch (...) {}
                }
                if (best.is_object()) out.push_back(best);
            }
            return out;
        };
        const nlohmann::json steps = r.value("steps", nlohmann::json::array());
        bool any = false;
        for (const auto& step : steps) {
            nlohmann::json feat = step.value("feature", nlohmann::json::object());
            nlohmann::json ops = nlohmann::json::array();
            if (feat.is_object() && !feat.empty()) {
                if (step.contains("selrefs") && step["selrefs"].is_object()) {
                    nlohmann::json refs = feat.value("refs", nlohmann::json::object());
                    for (auto it = step["selrefs"].begin(); it != step["selrefs"].end(); ++it) {
                        std::string sel = it.value().value("select", std::string());
                        int nn = it.value().value("n", 64);
                        refs[it.key()] = resolveSel(sel, nn);
                    }
                    feat["refs"] = refs;
                }
                ops.push_back({{"op", "add_feature"}, {"feature", feat}});
            } else if (step.contains("op")) {
                ops.push_back(step);
            } else {
                continue;
            }
            auto resp = st.docMirror.applyOps(st.worker, ops);
            any = true;
            if (resp.ok && !resp.aicm_path.empty()) { std::string le; st.loadDocMesh(resp.aicm_path, le); }
            std::printf("iconpipe[%s]: step '%s' ok=%d rev=%d\n", name.c_str(),
                        feat.value("type", step.value("op", std::string("?"))).c_str(),
                        (int)resp.ok, resp.revision);
            std::fflush(stdout);
        }
        if (!any) {
            std::printf("iconpipe[%s]: no build steps\n", name.c_str()); std::fflush(stdout);
            continue;
        }

        // Render the transparent thumbnail and write the PNG (same tick — see drain note above).
        const float yaw   = r.value("yaw", 35.0f);
        const float pitch = r.value("pitch", 28.0f);
        if (st.renderer) {
            st.renderer->renderThumbnail(yaw, pitch, ipPx, /*transparentBg=*/true);
            std::vector<unsigned char> rgba = st.renderer->readThumbnailRGBA(ipPx);
            // Opacity sanity: count non-transparent pixels so an empty render shows in the log.
            size_t opaque = 0; for (size_t i = 3; i < rgba.size(); i += 4) if (rgba[i] > 8) ++opaque;
            std::string out = ipOutDir + "/" + name + ".png";
            stbi_write_png(out.c_str(), ipPx, ipPx, 4, rgba.data(), ipPx * 4);
            std::printf("iconpipe[%s]: wrote %s (%dx%d, %zu/%d opaque px)\n", name.c_str(),
                        out.c_str(), ipPx, ipPx, opaque, ipPx * ipPx);
            std::fflush(stdout);
        }
    }

    st.iconPipeShotDone = true;  // frees the frame loop to exit (see app.cpp shotFrame gate)
    std::printf("iconpipe: complete — %d icon(s) written to %s\n", ipIndex, ipOutDir.c_str());
    std::fflush(stdout);
}

// Out-of-line ctor + dtor (rsRenderer is a unique_ptr to render::SplatRenderer, complete only here).
ScenarioRunner::ScenarioRunner() = default;
ScenarioRunner::~ScenarioRunner() = default;

// Shot-only native GL proof: a real PLY override or a valid parser fixture, two
// camera directions, and an isolated rotated anisotropic covariance probe.
// The private FBO avoids the frame loop's subsequent backbuffer clear.
void ScenarioRunner::runRevengSplat(AppState& st) {
    if (!rsInit) {
        rsInit = true;
        const char* sm = std::getenv("CHUDWARE_SHOT");
        rsWant = st.shot && sm && std::strcmp(sm, "reveng_splat") == 0;
    }
    if (!(rsWant && st.workerStarted && !rsDone && st.frame >= 5)) return;

    const char* repo = std::getenv("CHUDWARE_REPO");
    std::string base = repo ? std::string(repo) : std::string(".");
    rsSavePath = base + "/scratch/reveng_splat_shots";
    std::error_code ec;
    std::filesystem::create_directories(rsSavePath, ec);
    nlohmann::json report = {{"ok", false}, {"views", nlohmann::json::array()},
                             {"gl_errors", nlohmann::json::array()}};
    auto glErrors = [&](const char* phase) {
        for (int i = 0; i < 32; ++i) {
            GLenum error = glGetError();
            if (error == GL_NO_ERROR) break;
            report["gl_errors"].push_back({{"phase", phase}, {"code", error}});
        }
    };
    glErrors("entry");
    rsRenderer = std::make_unique<render::SplatRenderer>();
    std::string err;
    const char* overridePath = std::getenv("CHUDWARE_SPLAT_SMOKE_PATH");
    const bool realInput = overridePath && overridePath[0];
    const std::string plyPath = realInput ? std::string(overridePath)
                                        : base + "/host/tests/fixtures/splat_tiny.ply";
    report["source"] = plyPath;
    rsLoaded = rsRenderer->load(plyPath, err);
    Vec3 minimum, maximum;
    const bool bounded = rsLoaded && rsRenderer->bounds(minimum, maximum);
    report["loaded"] = rsLoaded;
    report["count"] = rsRenderer->count();
    report["load_error"] = err;
    report["bounds"] = {minimum.x, minimum.y, minimum.z, maximum.x, maximum.y, maximum.z};
    bool passed = !ec && bounded;
    if (ec) report["directory_error"] = ec.message();

    constexpr int W = 640, H = 480;
    GLint oldDrawFbo = 0, oldReadFbo = 0, oldViewport[4], oldScissor[4], oldPack = 4;
    GLfloat oldClearColor[4];
    GLboolean oldDepthMask = GL_TRUE, oldColorMask[4];
    const GLboolean oldScissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean oldDepthEnabled = glIsEnabled(GL_DEPTH_TEST);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &oldDrawFbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &oldReadFbo);
    glGetIntegerv(GL_VIEWPORT, oldViewport);
    glGetIntegerv(GL_SCISSOR_BOX, oldScissor);
    glGetIntegerv(GL_PACK_ALIGNMENT, &oldPack);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, oldClearColor);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &oldDepthMask);
    glGetBooleanv(GL_COLOR_WRITEMASK, oldColorMask);
    GLuint fbo = 0, colorTex = 0, depthRbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &colorTex);
    glBindTexture(GL_TEXTURE_2D, colorTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorTex, 0);
    glGenRenderbuffers(1, &depthRbo);
    glBindRenderbuffer(GL_RENDERBUFFER, depthRbo);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, H);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthRbo);
    const GLenum fbStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    report["fbo_status"] = fbStatus;
    passed = passed && fbStatus == GL_FRAMEBUFFER_COMPLETE;
    glErrors("fbo");

    auto camera = [&](Vec3 center, float radius, Vec3 direction) {
        Renderer::CameraXform cam;
        cam.center = center;
        cam.radius = radius;
        cam.dist = radius * 4.0f;
        cam.dir = normalize(direction);
        cam.eye = center + cam.dir * cam.dist;
        cam.right = normalize(cross(Vec3{0, 1, 0}, cam.dir));
        cam.up = cross(cam.dir, cam.right);
        cam.view = lookAt(cam.eye, center, cam.up);
        const float fov = Renderer::kFovDeg * 3.14159265f / 180.0f;
        cam.proj = perspective(fov, float(W) / H, radius * 0.01f, radius * 12.0f);
        cam.mvp = mul(cam.proj, cam.view);
        cam.halfHeight = cam.dist * std::tan(fov * 0.5f);
        cam.orthographic = false;
        cam.ssWidth = cam.vpWidth = W;
        cam.ssHeight = cam.vpHeight = H;
        return cam;
    };
    std::vector<unsigned char> rgba(W * H * 4), flip(W * H * 4);
    auto renderView = [&](render::SplatRenderer& renderer, const Renderer::CameraXform& cam,
                          const char* name, bool probe, bool expectEmpty = false) {
        glViewport(0, 0, W, H);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        const GLfloat clearDepth = 1.0f;
        glClearBufferfv(GL_DEPTH, 0, &clearDepth);
        // RGB zero is intentional: neither opaque clear alpha nor stale depth
        // can count as rendered coverage.
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        renderer.draw(cam);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        glErrors(name);
        size_t covered = 0, colored = 0, colorBins = 0;
        bool bins[4096] = {};
        double weight = 0, mx = 0, my = 0, xx = 0, xy = 0, yy = 0;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const unsigned char* p = &rgba[(size_t(y) * W + x) * 4];
                const int high = std::max({int(p[0]), int(p[1]), int(p[2])});
                const int low = std::min({int(p[0]), int(p[1]), int(p[2])});
                if (high <= 8) continue;
                ++covered;
                if (high - low > 8) ++colored;
                const int bin = (p[0] >> 4) * 256 + (p[1] >> 4) * 16 + (p[2] >> 4);
                if (!bins[bin]) { bins[bin] = true; ++colorBins; }
                const double w = double(p[0]) + p[1] + p[2];
                weight += w;
                mx += w * x; my += w * y;
                xx += w * x * x; xy += w * x * y; yy += w * y * y;
            }
        }
        double ratio = 0, correlation = 0;
        if (weight > 0) {
            mx /= weight; my /= weight;
            xx = std::max(0.0, xx / weight - mx * mx);
            xy = xy / weight - mx * my;
            yy = std::max(0.0, yy / weight - my * my);
            const double discriminant = std::sqrt((xx - yy) * (xx - yy) + 4 * xy * xy);
            ratio = std::sqrt((xx + yy + discriminant) /
                              std::max(1e-9, xx + yy - discriminant));
            correlation = xy / std::sqrt(std::max(1e-9, xx * yy));
        }
        bool viewOk = expectEmpty ? covered == 0 : covered >= 16 && colorBins >= 3;
        if (probe) viewOk = viewOk && colored >= 32 && ratio > 2.0 &&
                            std::abs(correlation) > 0.35;
        for (int y = 0; y < H; ++y)
            std::memcpy(&flip[size_t(H - 1 - y) * W * 4],
                        &rgba[size_t(y) * W * 4], size_t(W) * 4);
        const std::string path = rsSavePath + "/" + name + ".png";
        const bool pngOk = stbi_write_png(path.c_str(), W, H, 4, flip.data(), W * 4) != 0;
        report["views"].push_back({{"name", name}, {"ok", viewOk && pngOk},
            {"rgb_coverage", covered}, {"colored_pixels", colored}, {"rgb_bins", colorBins},
            {"axis_ratio", ratio}, {"xy_correlation", correlation}, {"png", path},
            {"png_written", pngOk}, {"eye", {cam.eye.x, cam.eye.y, cam.eye.z}}});
        passed = passed && viewOk && pngOk;
    };
    if (fbStatus == GL_FRAMEBUFFER_COMPLETE && bounded) {
        const Vec3 center = (minimum + maximum) * 0.5f;
        const float radius = std::max(0.001f, length(maximum - minimum) * 0.5f);
        renderView(*rsRenderer, camera(center, radius, {0.5f, 0.3f, 1.0f}),
                   "reveng_splat_01", false);
        renderView(*rsRenderer, camera(center, radius, {-1.0f, 0.2f, 0.4f}),
                   "reveng_splat_02", false);

        render::SplatRenderer probeRenderer;
        render::SplatCloud probeCloud;
        render::Gaussian probe;
        probe.scale = {0.7f, 0.1f, 0.05f};
        probe.rot[0] = 0.9659258f; probe.rot[3] = 0.2588190f;
        probe.color[0] = 0.9f; probe.color[1] = 0.2f; probe.color[2] = 0.05f;
        probe.opacity = 0.95f;
        probeCloud.gaussians.push_back(probe);
        probeRenderer.setCloud(std::move(probeCloud));
        renderView(probeRenderer, camera({}, 2.0f, {0, 0, 1}),
                   "reveng_splat_anisotropy", true);

        // A far-offscreen depth-elongated Gaussian must not project across the
        // image through an unbounded perspective Jacobian.
        render::SplatCloud offscreenCloud;
        render::Gaussian offscreen;
        offscreen.pos = {80.0f, 0.0f, 0.0f};
        offscreen.scale = {0.01f, 0.1f, 8.0f};
        offscreen.rot[0] = 1.0f;
        offscreen.color[0] = 0.1f; offscreen.color[1] = 0.9f; offscreen.color[2] = 0.1f;
        offscreen.opacity = 0.95f;
        offscreenCloud.gaussians.push_back(offscreen);
        probeRenderer.setCloud(std::move(offscreenCloud));
        renderView(probeRenderer, camera({}, 2.0f, {0, 0, 1}),
                   "reveng_splat_offscreen", false, true);
    }

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, oldDrawFbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, oldReadFbo);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &colorTex);
    glDeleteRenderbuffers(1, &depthRbo);
    glViewport(oldViewport[0], oldViewport[1], oldViewport[2], oldViewport[3]);
    glScissor(oldScissor[0], oldScissor[1], oldScissor[2], oldScissor[3]);
    if (oldScissorEnabled) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (oldDepthEnabled) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    glDepthMask(oldDepthMask);
    glColorMask(oldColorMask[0], oldColorMask[1], oldColorMask[2], oldColorMask[3]);
    glClearColor(oldClearColor[0], oldClearColor[1], oldClearColor[2], oldClearColor[3]);
    glPixelStorei(GL_PACK_ALIGNMENT, oldPack);
    glErrors("restore");
    passed = passed && report["gl_errors"].empty();
    report["ok"] = passed;
    const std::string diagnostics = report.dump(2);
    std::ofstream out(rsSavePath + "/diagnostics.json", std::ios::trunc);
    out << diagnostics << '\n';
    out.close();
    const bool diagnosticsWritten = bool(out);
    std::printf("reveng_splat: %s\n", diagnostics.c_str());
    std::fflush(stdout);
    rsCapture = rsSavePath + "/reveng_splat_01.png";
    rsDone = true;
    // A shot is an executable smoke, not a screenshot that silently succeeds
    // after a loader/shader/FBO/readback failure.
    if (!passed || !diagnosticsWritten) {
        std::fflush(nullptr);
        core::framestats::flushReport();
        std::_Exit(EXIT_FAILURE);
    }
}

// Appearance scenario (CHUDWARE_SHOT=appearance). Same frame-driven step machine + kSettle
// settling + per-step backbuffer capture (apCapture) as evalmass/m1. Flow: new part + box
// (a modeled part so the Appearance tab's live glass preview frosts real geometry) -> open the
// Settings modal jumped to the Appearance tab (index 0) -> settle -> capture. Unlike the older
// scenarios this one has no AppState want-flag: the runner reads CHUDWARE_SHOT itself (gated on
// st.shot so a stray env var in an interactive run can't hijack the frame loop).
void ScenarioRunner::runAppearance(AppState& st) {
    if (!apInit) {
        apInit = true;
        const char* sm = std::getenv("CHUDWARE_SHOT");
        apWant = st.shot && sm && std::strcmp(sm, "appearance") == 0;
    }
    if (!(apWant && st.workerStarted && !apDone && st.frame >= 5)) return;
    if (!apDirReady) {
        apDirReady = true;
        const char* repo = std::getenv("CHUDWARE_REPO");
        std::string base = repo ? std::string(repo) : std::string(".");
        apSavePath = base + "/scratch/appearance_shots";
        std::error_code ec; std::filesystem::create_directories(apSavePath, ec);
    }
    const int kSettle = 4;
    if (apSettle > 0) { --apSettle; return; }
    if (!apCapture.empty()) return;  // only advance when no capture is pending
    std::string err;
    // CHUDWARE_SHOT_SETTINGS_TAB=ai: every AI tab, Basic then Advanced at the normal width, then
    // narrow (1000x720) and phone (560x760) widths where the tab strip wraps.
    struct AiShot { int route; const char* name; bool advanced; int w, h; };
    static const AiShot kAiShots[] = {
        {SettingsAiModels,   "models_basic",    false, 0, 0},
        {SettingsAiBehavior, "behavior_basic",  false, 0, 0},
        {SettingsAiContext,  "context_basic",   false, 0, 0},
        {SettingsAiMemory,   "memory_basic",    false, 0, 0},
        {SettingsProviders,  "providers_basic", false, 0, 0},
        {SettingsAiConnect,  "connect_basic",   false, 0, 0},
        {SettingsAiModels,   "models",    true, 0, 0},
        {SettingsAiBehavior, "behavior",  true, 0, 0},
        {SettingsAiContext,  "context",   true, 0, 0},
        {SettingsAiMemory,   "memory",    true, 0, 0},
        {SettingsAiTools,    "tools",     true, 0, 0},
        {SettingsAiCoding,   "coding",    true, 0, 0},
        {SettingsAiAgents,   "agents",    true, 0, 0},
        {SettingsProviders,  "providers", true, 0, 0},
        {SettingsAiDeveloper, "developer", true, 0, 0},
        {SettingsAiRolePrompts, "role_prompts", true, 0, 0},
        {SettingsAiRules,    "rules",     true, 0, 0},
        {SettingsAiSkills,   "skills",    true, 0, 0},
        {SettingsAiModels,   "models_narrow",    true, 1000, 720},
        {SettingsAiCoding,   "coding_narrow",    true, 1000, 720},
        {SettingsAiModels,   "models_phone",     true, 560, 760},
        {SettingsAiAgents,   "agents_phone",     true, 560, 760},
    };
    static bool aiSeries = false, runtimeWaited = false;
    static size_t aiShot = 0;
    switch (apStep) {
        case 0: {  // modeled part: box 60x40x10 (mirrors evalmass's single-feature build)
            if (!st.docMirror.newPart(st.worker, err)) {
                std::printf("appearance: new_part FAILED: %s\n", err.c_str());
                std::fflush(stdout);
                apDone = true; break;
            }
            nlohmann::json ops = nlohmann::json::array();
            ops.push_back({{"op","add_feature"},{"feature",{
                {"type","box"},{"name","Box1"},{"params",{
                    {"length",{{"value",60.0},{"expr",nullptr}}},
                    {"width", {{"value",40.0},{"expr",nullptr}}},
                    {"height",{{"value",10.0},{"expr",nullptr}}}},
                },{"centered",true}}}});
            auto r = st.docMirror.applyOps(st.worker, ops);
            if (r.ok && !r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
            st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
            std::printf("appearance: box ok=%d rev=%d\n", (int)r.ok, r.revision);
            std::fflush(stdout);
            apSettle = kSettle; ++apStep; break;
        }
        case 1: {  // open Settings, jumped to the Appearance tab (index 0) by default.
            // CHUDWARE_SHOT_SETTINGS_TAB overrides the target SettingsRoute so this scenario
            // doubles as the capture path for any Settings page, AI tab or section (including the
            // retired indices 4..7, which the modal folds onto the AI tab that absorbed them).
            // The value "ai" captures every AI tab instead (case 3): Basic and Advanced at the
            // normal width, then at the narrow and phone widths.
            const char* tabEnv = std::getenv("CHUDWARE_SHOT_SETTINGS_TAB");
            int tab = 0;
            if (tabEnv && std::strcmp(tabEnv, "ai") == 0) {
                aiSeries = true;
                tab = SettingsAI;
            } else if (tabEnv && tabEnv[0]) {
                char* end = nullptr;
                long v = std::strtol(tabEnv, &end, 10);
                if (end != tabEnv && v >= 0 && v < 32) tab = (int)v;
            }
            st.openSettings = true;
            st.openSettingsTab = tab;
            std::printf("appearance: settings modal opened on tab %d\n", tab);
            std::fflush(stdout);
            apSettle = kSettle * 2; ++apStep; break;  // let the modal + glass preview settle
        }
        case 2: {  // capture the modal over the modeled part
            apCapture = apSavePath + "/appearance_01_settings.png";
            apSettle = kSettle; ++apStep; break;
        }
        case 3: {  // AI tab series: open the next tab (done when the table is exhausted)
            if (!aiSeries || aiShot >= sizeof(kAiShots) / sizeof(kAiShots[0])) {
                apDone = true;
                std::printf("appearance: scenario complete\n");
                std::fflush(stdout);
                break;
            }
            const AiShot& shot = kAiShots[aiShot];
            if (shot.w > 0) glfwSetWindowSize(st.win, shot.w, shot.h);
            st.settings.showAdvanced = shot.advanced;
            st.openSettings = true;
            st.openSettingsTab = shot.route;
            // The first Advanced tab starts the OMP runtime that answers omp_config_get: give
            // that first read time to land before capturing.
            const bool firstAdvanced = shot.advanced && !runtimeWaited;
            if (firstAdvanced) runtimeWaited = true;
            apSettle = firstAdvanced ? 240 : kSettle * 4;
            ++apStep; break;
        }
        case 4: {  // capture the AI tab opened by case 3, then go back for the next one
            char file[96];
            std::snprintf(file, sizeof(file), "/appearance_ai_%02d_%s.png", (int)aiShot + 1,
                          kAiShots[aiShot].name);
            apCapture = apSavePath + file;
            ++aiShot;
            apSettle = kSettle; apStep = 3; break;
        }
        default:
            apDone = true;
            std::printf("appearance: scenario complete\n");
            std::fflush(stdout);
            break;
    }
}

// Multi-document mid-edit verification (CHUDWARE_SHOT=multidoc). Same frame-driven step machine +
// kSettle settling + per-step backbuffer capture (mdCapture) as m1. The flow:
//   A: new Part A -> box + fillet (m1's ops) -> record A's tab index + doc id.
//   B (mid-edit on A): seed a viewport selection + hide a body, then open a feature-edit PM form
//      (openForCommand "fillet") WITHOUT committing. Capture multidoc_01_A_editing.png.
//   C: new Part B (parks A's session, re-seats subsystems to B) -> assert B's PM is FRESH (inactive)
//      -> box on B -> measure on B (eval_measure). Capture multidoc_02_B.png. Record B's index/id.
//   D: switch back to A -> assert A's PM form active, mirror re-pointed to A, hidden-body mask +
//      selection preserved. Capture multidoc_03_A_restored.png.
//   E: switch to B -> assert B's PM inactive AND B's measure window is B's (independent). Capture
//      multidoc_04_B_independent.png. Finish (endFrame Break).
void ScenarioRunner::runMultidoc(AppState& st) {
    if (!(st.wantMultidoc && st.workerStarted && !st.multidocShotDone)) return;
    if (!mdDirReady) {
        mdDirReady = true;
        const char* repo = std::getenv("CHUDWARE_REPO");
        std::string base = repo ? std::string(repo) : std::string(".");
        mdSavePath = base + "/scratch/multidoc_shots";
        std::error_code ec; std::filesystem::create_directories(mdSavePath, ec);
    }
    auto loadMesh = [&](const core::OpsResponse& r) {
        if (r.ok && !r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
    };
    // Build the box + fillet ops verbatim from m1 (so we reuse the engine contract, not invent one).
    auto buildBox = [&]() -> core::OpsResponse {
        nlohmann::json ops = nlohmann::json::array();
        ops.push_back({{"op","add_feature"},{"feature",{
            {"type","box"},{"name","Box1"},{"params",{
                {"length",{{"value",60.0},{"expr",nullptr}}},
                {"width", {{"value",40.0},{"expr",nullptr}}},
                {"height",{{"value",10.0},{"expr",nullptr}}},
                {"centered",true}}}}}});
        auto r = st.docMirror.applyOps(st.worker, ops); loadMesh(r);
        return r;
    };
    // Find vertical edges (axis ~ +Z) for the fillet — copied from m1's verticalEdges helper.
    auto verticalEdges = [&](int wantN) {
        std::vector<nlohmann::json> out;
        for (int tid = 1; tid <= 12 && (int)out.size() < wantN; ++tid) {
            std::string serr;
            std::string s = st.docMirror.resolvePick(st.worker, 1, "edge", tid, serr);
            if (s.empty()) continue;
            try {
                nlohmann::json o = nlohmann::json::parse(s);
                if (o.contains("axis") && o["axis"].is_array() && o["axis"].size() == 3 &&
                    std::fabs(o["axis"][2].get<double>()) > 0.9)
                    out.push_back(o);
            } catch (...) {}
        }
        return out;
    };
    auto buildFillet = [&]() -> core::OpsResponse {
        auto edges = verticalEdges(2);
        nlohmann::json arr = nlohmann::json::array();
        for (auto& e : edges) arr.push_back(e);
        nlohmann::json ops = nlohmann::json::array();
        ops.push_back({{"op","add_feature"},{"feature",{
            {"type","fillet"},{"name","Fillet1"},
            {"params",{{"radius",{{"value",4.0},{"expr",nullptr}}}}},
            {"refs",{{"edges",arr}}}}}});
        auto r = st.docMirror.applyOps(st.worker, ops); loadMesh(r);
        return r;
    };
    const int kSettle = 4;
    if (mdSettle > 0) { --mdSettle; return; }
    if (!mdCapture.empty()) return;  // only advance when no capture is pending
    std::string err;
    switch (mdStep) {
        case 0: {  // Part A: new part + box + fillet
            if (!st.docMirror.newPart(st.worker, err)) {
                std::printf("multidoc: new_part A FAILED: %s\n", err.c_str()); std::fflush(stdout);
                st.multidocShotDone = true; break;
            }
            st.addDocTab(false);
            buildBox();
            buildFillet();
            mdIdxA = st.activeTab;
            mdDocA = st.docMirror.docId();
            st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
            std::printf("multidoc: Part A built doc=%s tab=%d\n", mdDocA.c_str(), mdIdxA);
            std::fflush(stdout);
            ++mdStep; mdSettle = kSettle; break;
        }
        case 1: {  // Put A mid-edit: seed selection + hide a body, then open a PM form (no commit)
            // Seed a viewport selection (face 1 of body 1) so the restore can be asserted later.
            render::PickHit hit;
            hit.body_id = 1; hit.kind = render::PickKind::Face; hit.topo_id = 1;
            st.selection.selectOne(hit);
            // Hide body slot 0 (the box body) — the hidden-body mask is parked/restored by the
            // DocSession swap, so it doubles as a model-state preservation probe.
            if (!st.bodyVisible.empty()) { st.bodyVisible[0] = 0; st.applyBodyVisibility(); }
            // Open a feature-edit PM form WITHOUT committing (leave active_ true).
            st.propertyManager->openForCommand(st, "fillet");
            std::printf("multidoc: A mid-edit pm_active=%d sel=%zu body0_hidden=%d\n",
                        (int)st.propertyManager->active(), st.selection.size(),
                        (int)(!st.bodyVisible.empty() && st.bodyVisible[0] == 0));
            std::fflush(stdout);
            mdCapture = mdSavePath + "/multidoc_01_A_editing.png"; ++mdStep; mdSettle = kSettle;
            break;
        }
        case 2: {  // Part B: new part (parks A's session) -> assert B's PM is fresh -> box -> measure
            if (!st.docMirror.newPart(st.worker, err)) {
                std::printf("multidoc: new_part B FAILED: %s\n", err.c_str()); std::fflush(stdout);
                st.multidocShotDone = true; break;
            }
            st.addDocTab(false);   // parks A's session, re-seats subsystems at B's fresh instances
            // B's PropertyManager is a fresh per-document instance — it must NOT be active.
            mdPassBFresh = !st.propertyManager->active();
            std::printf("multidoc: B fresh PM active=%d -> %s\n",
                        (int)st.propertyManager->active(), mdPassBFresh ? "PASS" : "FAIL");
            std::fflush(stdout);
            buildBox();
            mdIdxB = st.activeTab;
            mdDocB = st.docMirror.docId();
            // Measure on B (eval_measure with no selection still opens the Measure window on B's
            // per-document EvaluateDialogs — that's what we assert is independent of A later).
            st.evaluateDialogs->handleCommand(st, "eval_measure");
            mdPassBMeasure = (st.evaluateDialogs->openWindowKind() == "measure");
            std::printf("multidoc: B built doc=%s tab=%d measure_window='%s'\n",
                        mdDocB.c_str(), mdIdxB, st.evaluateDialogs->openWindowKind().c_str());
            std::fflush(stdout);
            mdCapture = mdSavePath + "/multidoc_02_B.png"; ++mdStep; mdSettle = kSettle;
            break;
        }
        case 3: {  // Switch back to A -> assert PM form + selection + hidden-body mask all preserved
            st.switchToTab(mdIdxA);
            mdPassPm   = st.propertyManager->active();           // A's PM form survived
            mdPassDoc  = (st.docMirror.docId() == mdDocA);       // mirror re-pointed at A
            mdPassMask = (!st.bodyVisible.empty() && st.bodyVisible[0] == 0);  // hidden body restored
            mdPassSel  = (st.selection.size() == 1);             // viewport selection restored
            std::printf("multidoc: back-to-A pm_active=%d -> %s\n",
                        (int)mdPassPm, mdPassPm ? "PASS" : "FAIL");
            std::printf("multidoc: back-to-A mirror_doc=%s expect=%s -> %s\n",
                        st.docMirror.docId().c_str(), mdDocA.c_str(),
                        mdPassDoc ? "PASS" : "FAIL");
            std::printf("multidoc: back-to-A body0_hidden=%d -> %s\n",
                        (int)mdPassMask, mdPassMask ? "PASS" : "FAIL");
            std::printf("multidoc: back-to-A selection=%zu -> %s\n",
                        st.selection.size(), mdPassSel ? "PASS" : "FAIL");
            std::fflush(stdout);
            mdCapture = mdSavePath + "/multidoc_03_A_restored.png"; ++mdStep; mdSettle = kSettle;
            break;
        }
        case 4: {  // Switch to B -> assert B's PM independent (inactive) + B's measure window intact
            st.switchToTab(mdIdxB);
            mdPassBIndep = !st.propertyManager->active();        // B never had a form -> still none
            bool bMeasureNow = (st.evaluateDialogs->openWindowKind() == "measure");
            // B keeps ITS measure window; A's evaluate dialogs are a different instance (so the
            // measure window is genuinely B's, not leaked from A which never measured).
            std::printf("multidoc: at-B pm_active=%d -> %s\n",
                        (int)st.propertyManager->active(), mdPassBIndep ? "PASS" : "FAIL");
            std::printf("multidoc: at-B measure_window='%s' -> %s\n",
                        st.evaluateDialogs->openWindowKind().c_str(),
                        bMeasureNow ? "PASS" : "FAIL");
            std::fflush(stdout);
            mdPassBMeasure = mdPassBMeasure && bMeasureNow;
            mdCapture = mdSavePath + "/multidoc_04_B_independent.png"; ++mdStep; mdSettle = kSettle;
            break;
        }
        case 5: {  // Part C: new part (scales the DocSession to a third doc) + box + a DIFFERENT mid-edit
            if (!st.docMirror.newPart(st.worker, err)) {
                std::printf("multidoc: new_part C FAILED: %s\n", err.c_str()); std::fflush(stdout);
                st.multidocShotDone = true; break;
            }
            st.addDocTab(false);   // parks B's session, re-seats subsystems at C's fresh instances
            // C's PropertyManager is a fresh per-document instance — it must NOT be active.
            mdPassCFresh = !st.propertyManager->active();
            std::printf("multidoc: C fresh PM active=%d -> %s\n",
                        (int)st.propertyManager->active(), mdPassCFresh ? "PASS" : "FAIL");
            std::fflush(stdout);
            buildBox();
            mdIdxC = st.activeTab;
            mdDocC = st.docMirror.docId();
            // Give C a mid-edit that is DISTINGUISHABLE from A's (A = fillet form, 1 selection, body0
            // hidden). C opens a CHAMFER form and seeds NO viewport selection + hides NOTHING, so the
            // form type AND the selection/mask differ from A. This is what proves a switch restores the
            // RIGHT doc's edit state rather than leaking A's.
            st.selection.clear();
            st.propertyManager->openForCommand(st, "chamfer");
            std::printf("multidoc: C built doc=%s tab=%d pm_active=%d form='%s' sel=%zu\n",
                        mdDocC.c_str(), mdIdxC, (int)st.propertyManager->active(),
                        st.propertyManager->activeFormType().c_str(), st.selection.size());
            std::fflush(stdout);
            mdCapture = mdSavePath + "/multidoc_05_C_editing.png"; ++mdStep; mdSettle = kSettle;
            break;
        }
        case 6: {  // A<->C hop 1: switch to A — A's FILLET form + selection + hidden mask still intact
            st.switchToTab(mdIdxA);
            bool pm   = st.propertyManager->active();
            bool doc  = (st.docMirror.docId() == mdDocA);
            bool form = (st.propertyManager->activeFormType() == "fillet");  // A's form, not C's chamfer
            bool mask = (!st.bodyVisible.empty() && st.bodyVisible[0] == 0);
            bool sel  = (st.selection.size() == 1);
            mdPassChop[0] = pm && doc && form && mask && sel;
            std::printf("multidoc: A<->C hop 1 pm=%d doc=%s form='%s' mask=%d sel=%zu rev=%d -> %s\n",
                        (int)pm, st.docMirror.docId().c_str(),
                        st.propertyManager->activeFormType().c_str(),
                        (int)mask, st.selection.size(), st.docMirror.revision(),
                        mdPassChop[0] ? "PASS" : "FAIL");
            std::fflush(stdout);
            mdCapture = mdSavePath + "/multidoc_07_A_after_C.png"; ++mdStep; mdSettle = kSettle;
            break;
        }
        case 7: {  // A<->C hop 2: switch to C — C's CHAMFER form + C's empty selection (distinct from A)
            st.switchToTab(mdIdxC);
            bool pm   = st.propertyManager->active();
            bool doc  = (st.docMirror.docId() == mdDocC);
            bool form = (st.propertyManager->activeFormType() == "chamfer");  // C's form, not A's fillet
            bool sel  = (st.selection.size() == 0);  // C seeded no selection; A had 1 -> distinct
            mdPassChop[1] = pm && doc && form && sel;
            std::printf("multidoc: A<->C hop 2 pm=%d doc=%s form='%s' sel=%zu rev=%d -> %s\n",
                        (int)pm, st.docMirror.docId().c_str(),
                        st.propertyManager->activeFormType().c_str(),
                        st.selection.size(), st.docMirror.revision(),
                        mdPassChop[1] ? "PASS" : "FAIL");
            std::fflush(stdout);
            mdCapture = mdSavePath + "/multidoc_06_C_restored.png"; ++mdStep; mdSettle = kSettle;
            break;
        }
        case 8: {  // A<->C hop 3: switch back to A — fillet/selection/mask still intact (cached path)
            st.switchToTab(mdIdxA);
            bool pm   = st.propertyManager->active();
            bool doc  = (st.docMirror.docId() == mdDocA);
            bool form = (st.propertyManager->activeFormType() == "fillet");
            bool mask = (!st.bodyVisible.empty() && st.bodyVisible[0] == 0);
            bool sel  = (st.selection.size() == 1);
            mdPassChop[2] = pm && doc && form && mask && sel;
            std::printf("multidoc: A<->C hop 3 pm=%d doc=%s form='%s' mask=%d sel=%zu rev=%d -> %s\n",
                        (int)pm, st.docMirror.docId().c_str(),
                        st.propertyManager->activeFormType().c_str(),
                        (int)mask, st.selection.size(), st.docMirror.revision(),
                        mdPassChop[2] ? "PASS" : "FAIL");
            std::fflush(stdout);
            ++mdStep; mdSettle = kSettle;
            break;
        }
        case 9: {  // A<->C hop 4: switch to C — chamfer/empty-selection still intact (independence holds)
            st.switchToTab(mdIdxC);
            bool pm   = st.propertyManager->active();
            bool doc  = (st.docMirror.docId() == mdDocC);
            bool form = (st.propertyManager->activeFormType() == "chamfer");
            bool sel  = (st.selection.size() == 0);
            mdPassChop[3] = pm && doc && form && sel;
            std::printf("multidoc: A<->C hop 4 pm=%d doc=%s form='%s' sel=%zu rev=%d -> %s\n",
                        (int)pm, st.docMirror.docId().c_str(),
                        st.propertyManager->activeFormType().c_str(),
                        st.selection.size(), st.docMirror.revision(),
                        mdPassChop[3] ? "PASS" : "FAIL");
            std::fflush(stdout);
            ++mdStep; mdSettle = kSettle;
            break;
        }
        default: {
            bool allChop = mdPassChop[0] && mdPassChop[1] && mdPassChop[2] && mdPassChop[3];
            bool allPass = mdPassPm && mdPassDoc && mdPassMask && mdPassSel &&
                           mdPassBFresh && mdPassBIndep && mdPassBMeasure &&
                           mdPassCFresh && allChop;
            if (allPass) {
                std::printf("multidoc: ALL PASS\n");
            } else {
                std::printf("multidoc: FAIL");
                if (!mdPassPm)       std::printf(" A-pm-preserved");
                if (!mdPassDoc)      std::printf(" A-mirror-repointed");
                if (!mdPassMask)     std::printf(" A-hidden-mask");
                if (!mdPassSel)      std::printf(" A-selection");
                if (!mdPassBFresh)   std::printf(" B-pm-fresh");
                if (!mdPassBIndep)   std::printf(" B-pm-independent");
                if (!mdPassBMeasure) std::printf(" B-measure-independent");
                if (!mdPassCFresh)   std::printf(" C-pm-fresh");
                for (int k = 0; k < 4; ++k)
                    if (!mdPassChop[k]) std::printf(" A<->C-hop%d", k + 1);
                std::printf("\n");
            }
            std::fflush(stdout);
            st.multidocShotDone = true;
            break;
        }
    }
}

// Tab-switch latency harness (CHUDWARE_SHOT=tabperf). Builds two real box parts, then hammers
// A<->B via the same switchToTab path the doc-tab strip uses. logTabPerf in core/doc_tabs.cpp
// prints "[perf] tab_switch ..." to stderr for each switch; collect those lines after the run.
// Intentionally measurement-only — no UI assertions, no per-step screenshots.
void ScenarioRunner::runTabPerf(AppState& st) {
    if (!(st.wantTabPerf && st.workerStarted && !st.tabPerfShotDone)) return;
    auto loadMesh = [&](const core::OpsResponse& r) {
        if (r.ok && !r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
    };
    auto buildBox = [&](double L, double W, double H) -> core::OpsResponse {
        nlohmann::json ops = nlohmann::json::array();
        ops.push_back({{"op","add_feature"},{"feature",{
            {"type","box"},{"name","Box1"},{"params",{
                {"length",{{"value",L},{"expr",nullptr}}},
                {"width", {{"value",W},{"expr",nullptr}}},
                {"height",{{"value",H},{"expr",nullptr}}},
                {"centered",true}}}}}});
        auto r = st.docMirror.applyOps(st.worker, ops); loadMesh(r);
        return r;
    };
    // One settle frame between switches so the GPU-cache park/bind path settles and any
    // deferred mesh drain from the previous switch has a chance to finish.
    const int kSettle = 2;
    if (tpSettle > 0) { --tpSettle; return; }
    std::string err;
    switch (tpStep) {
        case 0: {  // Part A
            if (!st.docMirror.newPart(st.worker, err)) {
                std::printf("tabperf: new_part A FAILED: %s\n", err.c_str()); std::fflush(stdout);
                st.tabPerfShotDone = true; break;
            }
            st.addDocTab(false);
            auto r = buildBox(60.0, 40.0, 10.0);
            tpIdxA = st.activeTab;
            std::printf("tabperf: Part A doc=%s tab=%d ok=%d\n",
                        st.docMirror.docId().c_str(), tpIdxA, (int)r.ok);
            std::fflush(stdout);
            ++tpStep; tpSettle = kSettle; break;
        }
        case 1: {  // Part B (parks A's session + GPU cache)
            if (!st.docMirror.newPart(st.worker, err)) {
                std::printf("tabperf: new_part B FAILED: %s\n", err.c_str()); std::fflush(stdout);
                st.tabPerfShotDone = true; break;
            }
            st.addDocTab(false);
            auto r = buildBox(80.0, 50.0, 20.0);
            tpIdxB = st.activeTab;
            std::printf("tabperf: Part B doc=%s tab=%d ok=%d (A tab=%d)\n",
                        st.docMirror.docId().c_str(), tpIdxB, (int)r.ok, tpIdxA);
            std::fflush(stdout);
            // Prime: switch A then B once so both sessions hold a GPU cache before the timed loop.
            // These two switches are still timed (logTabPerf fires) and count toward the total.
            ++tpStep; tpSettle = kSettle; break;
        }
        case 2: {
            // Alternate A <-> B until we have kTabPerfSwitches timed switches.
            if (tpSwitches >= kTabPerfSwitches) {
                std::printf("tabperf: done switches=%d\n", tpSwitches);
                std::fflush(stdout);
                st.tabPerfShotDone = true;
                break;
            }
            const int target = (tpSwitches % 2 == 0) ? tpIdxA : tpIdxB;
            st.switchToTab(target);
            ++tpSwitches;
            if (tpSwitches == 1 || tpSwitches == kTabPerfSwitches || (tpSwitches % 6) == 0) {
                std::printf("tabperf: switch %d/%d -> tab %d doc=%s\n",
                            tpSwitches, kTabPerfSwitches, target, st.docMirror.docId().c_str());
                std::fflush(stdout);
            }
            tpSettle = kSettle;
            break;
        }
        default:
            st.tabPerfShotDone = true;
            break;
    }
}

// Frame-driven GUI cost harness. Geometry goes through DocMirror; camera requests and injected
// mouse positions feed the same viewport render/hover paths as interactive navigation.
void ScenarioRunner::runFramePerf(AppState& st) {
    namespace FS = core::framestats;
    if (!fpInit) {
        fpInit = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        fpWant = st.shot && mode && std::strcmp(mode, "frameperf") == 0;
        if (!fpWant) return;
        FS::setPhase("setup");
        fpStarted = pipingNow();
        st.showRibbon = true;
        st.showFeatureTree = true;
        st.showAIPanel = false;
        st.settings.copilotCollapsed = false;
        st.activeWorkspace = AppState::Workspace::Model;
        st.shotWorkspacePin = static_cast<int>(AppState::Workspace::Model);
    }
    if (!fpWant || fpDone) return;
    ui::anim::requestFrames();
    auto fail = [&](const std::string& why) {
        std::fprintf(stderr, "frameperf: FAILED step=%d: %s\n", fpStep, why.c_str());
        FS::setPhase("failed");
        fpDone = fpFailed = true;
    };
    if (pipingNow() - fpStarted > 300.0) {
        fail("timed out waiting for the frame-driven scenario");
        return;
    }
    if (!st.workerStarted || st.frame < 5) return;
    auto loadMesh = [&](const core::OpsResponse& r) {
        std::string err;
        if (!r.ok || r.aicm_path.empty() || !st.loadDocMesh(r.aicm_path, err)) {
            fail(r.error_message + (err.empty() ? "" : ": " + err));
            return false;
        }
        return true;
    };
    auto dim = [](double value) {
        return nlohmann::json{{"value", value}, {"expr", nullptr}};
    };
    switch (fpStep) {
    case 0: {
        std::string err;
        if (!st.docMirror.newPart(st.worker, err)) { fail("new part: " + err); return; }
        st.clearViewportForNewDoc();
        st.addDocTab(/*isAssembly=*/false);
        ++fpStep;
        return;
    }
    case 1: {
        const auto ops = nlohmann::json::array({{{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"name", "Frame performance plate"}, {"params", {
                {"length", dim(90)}, {"width", dim(65)}, {"height", dim(18)},
                {"centered", true}}}}}}});
        if (loadMesh(st.docMirror.applyOps(st.worker, ops))) ++fpStep;
        return;
    }
    case 2: {
        nlohmann::json edges = nlohmann::json::array();
        for (int tid = 1; tid <= 12 && edges.size() < 4; ++tid) {
            std::string err;
            const std::string selector = st.docMirror.resolvePick(st.worker, 1, "edge", tid, err);
            auto edge = nlohmann::json::parse(selector, nullptr, false);
            if (edge.is_object() && edge.contains("axis") && edge["axis"].is_array() &&
                edge["axis"].size() == 3 && edge["axis"][2].is_number() &&
                std::fabs(edge["axis"][2].get<double>()) > 0.9)
                edges.push_back(std::move(edge));
        }
        if (edges.size() != 4) { fail("could not resolve the four vertical box edges"); return; }
        const auto ops = nlohmann::json::array({{{"op", "add_feature"}, {"feature", {
            {"type", "fillet"}, {"name", "Corner rounds"},
            {"params", {{"radius", dim(4)}}}, {"refs", {{"edges", edges}}}}}}});
        if (loadMesh(st.docMirror.applyOps(st.worker, ops))) ++fpStep;
        return;
    }
    case 3: {
        nlohmann::json positions = nlohmann::json::array();
        for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x)
                positions.push_back({x * 26.0, y * 18.0});
        const auto ops = nlohmann::json::array({{{"op", "add_feature"}, {"feature", {
            {"type", "hole"}, {"name", "Nine through bores"}, {"params", {
                {"style", "simple"}, {"standard", "custom"}, {"diameter", dim(7)},
                {"end", "through_all"}, {"positions", positions}}},
            {"refs", {{"face", {{"of", "face"}, {"side", "top"}}}}}}}}});
        if (!loadMesh(st.docMirror.applyOps(st.worker, ops))) return;
        ui::cancelCameraAnimation();
        st.animActive = false;
        st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
        fpIdleFrames = 0;
        ++fpStep;
        return;
    }
    case 4:
        if (st.rpc.busy() || st.rebuildsInFlight > 0 ||
            (st.simClient && st.simClient->busy()) || !st.hasDocMesh) {
            fpIdleFrames = 0;
            return;
        }
        if (++fpIdleFrames >= 12) { ++fpStep; fpFrames = 0; }
        return;
    case 5:
        FS::setPhase("orbit");
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        // Zero-duration requests land on the exact next yaw when the viewport calls
        // tickCameraAnimation, then its ordinary renderOrbit draws once (not a second render).
        st.animDur = 0.0f;
        ui::requestCameraAnimation(st, 35.0f + (fpFrames + 1) * 1.2f, 28.0f, 1.0f);
        if (++fpFrames == 300) { ++fpStep; fpFrames = 0; }
        return;
    case 6: {
        FS::setPhase("hover");
        if (fpFrames > 0 && st.pickReady) ++fpHoverPicks;
        ImVec2 lo, hi;
        if (!ui::viewportClearRect(lo, hi) || hi.x - lo.x < 40 || hi.y - lo.y < 40) {
            fail("no usable viewport rectangle for the hover sweep");
            return;
        }
        const float x = (fpFrames % 30 + 0.5f) / 30.0f;
        const float y = (fpFrames / 30 + 0.5f) / 10.0f;
        ImGui::GetIO().AddMousePosEvent(lo.x + (hi.x - lo.x) * (0.15f + x * 0.7f),
                                     lo.y + (hi.y - lo.y) * (0.15f + y * 0.7f));
        if (++fpFrames == 300) { ++fpStep; fpFrames = 0; }
        return;
    }
    case 7: {
        if (st.pickReady) ++fpHoverPicks; // include the last rendered hover frame
        if (fpHoverPicks < 250) {
            fail("the synthetic mouse did not exercise viewport ID picking (" +
                 std::to_string(fpHoverPicks) + "/300 frames)");
            return;
        }
        FS::setPhase("copilot_setup");
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        ui::ensureConversations(st);
        ui::syncChatToDoc(st);
        st.chat.clear();
        st.chat.reserve(160);
        for (int i = 0; i < 160; ++i) {
            ChatMsg message;
            message.fromUser = i % 2 == 0;
            message.ts = 1.7e9 + i;
            message.text = message.fromUser
                ? "Review the mounting plate's corner radii, nine-hole spacing and machining "
                  "access. Keep the dimensions editable and preserve the bolt interfaces."
                : "### Plate review " + std::to_string(i / 2 + 1) +
                  "\nThe feature history retains the box, four corner rounds and nine through "
                  "bores. Check the hole-to-edge clearance and the cutter access from both sides."
                  "\n\n| Parameter | Value |\n|---|---|\n| Plate | 90 x 65 x 18 mm |"
                  "\n| Corner radius | 4 mm |\n| Bore diameter | 7 mm |"
                  "\n\n```text\nFeature order: base -> corner rounds -> bores\n```";
            st.chat.push_back(std::move(message));
        }
        st.designStarted = true;
        st.showAIPanel = true;
        st.showTaskList = st.showArtifacts = st.showSessionsPicker = st.showAISettingsOverlay = false;
        ++fpStep;
        return;
    }
    case 8:
        FS::setPhase("copilot");
        if (++fpFrames == 300) { ++fpStep; fpFrames = 0; }
        return;
    case 9: {
        using WS = AppState::Workspace;
        static constexpr struct { WS workspace; const char* phase; } kWorkspaces[] = {
            {WS::Model, "workspace_model"}, {WS::Drawing, "workspace_drawing"},
            {WS::Simulate, "workspace_simulate"}, {WS::Electronics, "workspace_electronics"},
            {WS::Manufacture, "workspace_manufacture"}, {WS::PLM, "workspace_plm"},
            {WS::PartsLibrary, "workspace_parts_library"}, {WS::AI, "workspace_ai"},
        };
        const auto& entry = kWorkspaces[fpFrames / 40];
        FS::setPhase(entry.phase);
        st.activeWorkspace = entry.workspace; // same workspace switch as runWorkspaces
        st.shotWorkspacePin = static_cast<int>(entry.workspace);
        if (++fpFrames == 8 * 40) ++fpStep;
        return;
    }
    default:
        FS::setPhase("final_capture");
        fpDone = true;
        std::printf("frameperf: complete; orbit=300 hover=300 picks=%d copilot=300 workspaces=8x40\n",
                    fpHoverPicks);
        std::fflush(stdout);
        return;
    }
}

// Engineering-drawing scenario (CHUDWARE_SHOT=drawing). Build a plate with a Ø12 bore and a 4-hole
// pattern, Make Drawing (one drawing_make: ISO frame + title block, third-angle layout at one
// standard scale, auto-dimensions, centre marks/lines), fill the title block, tolerance a dim,
// add a section, export PDF/DXF/SVG, then re-arrange first-angle. Self-checking: every check
// prints PASS/CHECK. Captures drawing_01_third_angle.png and drawing_02_first_angle.png.
void ScenarioRunner::runDrawing(AppState& st) {
    if (!(st.wantDrawing && st.workerStarted && !st.drawingShotDone && st.frame >= 5)) return;
    if (!dwgDirReady) {
        dwgDirReady = true;
        const char* repo = std::getenv("CHUDWARE_REPO");
        std::string base = repo ? std::string(repo) : std::string(".");
        dwgSavePath = base + "/scratch/drawing_shots";
        std::error_code ec; std::filesystem::create_directories(dwgSavePath, ec);
    }
    auto vid_of = [](const nlohmann::json& v) -> std::string {
        std::string id = v.value("view_id", std::string());
        return id.empty() ? v.value("id", std::string()) : id;
    };
    const int kSettle = 5;
    if (dwgSettle > 0) { --dwgSettle; return; }
    if (!dwgCapture.empty()) return;
    std::string err;
    // Exercise the actual three-click drawing tool in inches. The new drawing
    // must survive placement and render again with exactly one more annotation.
    if (dwgStep >= 2 && std::getenv("CHUDWARE_SHOT_DRAWING_DIMENSION")) {
        static size_t before = 0;
        auto fail = [&](const char* reason) {
            std::fprintf(stderr, "drawing dimension FAILED: %s %s\n", reason, err.c_str());
            std::fflush(stderr);
            dwgCapture = dwgSavePath + "/failed.png";
            st.drawingShotDone = true;
        };
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        if (!st.activeTabIsDrawing()) { fail("missing drawing"); return; }
        auto& tab = st.docTabs[st.activeTab];
        if (tab.drawFetching) return;
        if (dwgStep == 2) {
            nlohmann::json r;
            if (!st.worker.call("drawing_set_units", {{"doc_id", tab.drawingDocId}, {"system", "IPS"}}, r, err) ||
                !st.worker.call("drawing_arrange", {{"doc_id", tab.drawingDocId}, {"sheet_id", "s1"},
                                {"projection", "third"}, {"scale", 2.0}}, r, err) ||
                !r.contains("drawing")) {
                fail("cannot set up sheet"); return;
            }
            tab.drawingDoc = r["drawing"];
            tab.drawNeedFit = true;
            drawingHandleCommand(st, "dwg_smart_dim");
            dwgStep = 3; dwgSettle = kSettle;
            return;
        }
        const auto& sheet = tab.drawingDoc.at("sheets").at(0);
        const nlohmann::json* front = nullptr;
        for (const auto& v : sheet.at("views"))
            if (v.value("orientation", "") == "front") { front = &v; break; }
        if (!front || !front->contains("bbox")) { fail("missing front view"); return; }
        const size_t annotations = front->value("annotations", nlohmann::json::array()).size();
        if (dwgStep == 3) before = annotations;
        const int click = (dwgStep - 3) / 3;
        auto& io = ImGui::GetIO();
        if (click < 3) {
            auto* win = ImGui::FindWindowByName("Viewport###Viewport");
            if (!win) { fail("missing viewport"); return; }
            const auto& bb = front->at("bbox");
            const float left = bb.at(0).get<float>(), right = bb.at(2).get<float>();
            const float x = click == 0 ? left : click == 1 ? right : (left + right) / 2;
            const float y = bb.at(3).get<float>() + (click == 2 ? 10.0f : 0.0f);
            const ImVec2 origin = win->DC.CursorStartPos;
            io.AddMousePosEvent(origin.x + tab.drawPanX + x * tab.drawZoom,
                                origin.y + tab.drawPanY - y * tab.drawZoom);
            const int phase = (dwgStep - 3) % 3;
            if (phase == 1) io.AddMouseButtonEvent(0, true);
            if (phase == 2) io.AddMouseButtonEvent(0, false);
            if (phase == 0 && tab.dimStage != click) { fail("unexpected placement stage"); return; }
            ++dwgStep;
            return;
        }
        if (dwgStep++ == 12) { dwgSettle = kSettle; return; }
        if (tab.dimStage != 0 || annotations != before + 1) { fail("dimension count or stage"); return; }
        std::printf("drawing dimension PASS: %zu -> %zu annotations\n", before, annotations);
        dwgCapture = dwgSavePath + "/dimension.png";
        st.drawingShotDone = true;
        return;
    }
    switch (dwgStep) {
        case 0: {  // new part + plate (80x50x12) with a central through hole (-> a circle in top view)
            if (!st.docMirror.newPart(st.worker, err)) {
                std::printf("drawing: new_part FAILED: %s\n", err.c_str()); std::fflush(stdout);
                st.drawingShotDone = true; break;
            }
            st.addDocTab(false);
            nlohmann::json ops = nlohmann::json::array();
            ops.push_back({{"op","add_feature"},{"feature",{
                {"type","box"},{"name","Plate"},{"params",{
                    {"length",{{"value",80.0},{"expr",nullptr}}},
                    {"width", {{"value",50.0},{"expr",nullptr}}},
                    {"height",{{"value",12.0},{"expr",nullptr}}},
                    {"centered",true}}}}}});
            ops.push_back({{"op","add_feature"},{"feature",{
                {"type","cylinder"},{"name","Bore"},{"params",{
                    {"radius",{{"value",6.0},{"expr",nullptr}}},
                    {"height",{{"value",16.0},{"expr",nullptr}}},
                    {"centered",true},{"mode","cut"}}}}}});
            ops.push_back({{"op","add_feature"},{"feature",{
                {"type","hole"},{"name","Mounting Holes"},{"params",{
                    {"style","simple"},{"standard","custom"},
                    {"diameter",{{"value",6.6},{"expr",nullptr}}},{"end","through_all"},
                    {"positions", nlohmann::json::array({nlohmann::json::array({30.0, 17.0}),
                                                         nlohmann::json::array({-30.0, 17.0}),
                                                         nlohmann::json::array({30.0, -17.0}),
                                                         nlohmann::json::array({-30.0, -17.0})})}}},
                {"refs",{{"face",{{"of","face"},{"side","top"}}}}}}}});
            auto r = st.docMirror.applyOps(st.worker, ops);
            if (r.ok && !r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
            std::printf("drawing: plate+hole ok=%d rev=%d\n", (int)r.ok, r.revision);
            std::fflush(stdout);
            dwgSettle = kSettle; ++dwgStep; break;
        }
        case 1: {  // Make Drawing -> standard views; ribbon swaps to the drawing tabs
            st.makeDrawing();
            std::printf("drawing: makeDrawing activeTab=%d isDrawing=%d\n",
                        st.activeTab, (int)st.activeTabIsDrawing());
            std::fflush(stdout);
            dwgSettle = kSettle; ++dwgStep; break;
        }
        case 2: {  // Detailing on top of the auto-dimensioned sheet + section + exports
            if (!st.activeTabIsDrawing()) {
                std::printf("drawing: NO drawing tab after makeDrawing CHECK\n"); std::fflush(stdout);
                st.drawingShotDone = true; break;
            }
            AppState::DocTab& tab = st.docTabs[st.activeTab];
            auto sheet0 = [&]() -> nlohmann::json {
                if (tab.drawingDoc.contains("sheets") && tab.drawingDoc["sheets"].is_array() &&
                    !tab.drawingDoc["sheets"].empty())
                    return tab.drawingDoc["sheets"][0];
                return nlohmann::json::object();
            };
            {
                const nlohmann::json sh = sheet0();
                int views = 0, anns = 0;
                for (const auto& v : sh.value("views", nlohmann::json::array())) {
                    if (v.value("type", std::string()) == "table_overlay") continue;
                    ++views;
                    anns += (int)v.value("annotations", nlohmann::json::array()).size();
                }
                const bool framed = sh.contains("frame") && sh["frame"].is_object() &&
                                    !sh["frame"].value("texts", nlohmann::json::array()).empty();
                const std::string proj =
                    sh.value("title_block", nlohmann::json::object()).value("projection", std::string());
                std::printf("drawing: make_drawing views=%d annotations=%d frame=%d projection=%s %s\n",
                            views, anns, (int)framed, proj.c_str(),
                            (views >= 4 && anns > 0 && framed && proj == "third") ? "PASS" : "CHECK");
            }
            nlohmann::json r3;
            const bool tb_ok = st.worker.call(
                "drawing_set_titleblock",
                {{"doc_id", tab.drawingDocId}, {"sheet_id", "s1"},
                 {"fields", {{"title", "MOUNTING PLATE"}, {"part_number", "CW-PLT-0042"},
                             {"drawn_by", "Designer"}, {"checked_by", "QA"},
                             {"material", "AL 6061-T6"}, {"finish", "ANODISE CLEAR"},
                             {"general_tolerance", "ISO 2768-m"}, {"company", "CHUDWARE"},
                             {"rev", "A"}}}},
                r3, err);
            st.refreshDrawingTab(st.activeTab);
            // Make the first linear dim a critical +/-0.1 tolerance.
            std::string tvid, tann, top_vid;
            nlohmann::json top_bbox;
            for (const auto& v : sheet0().value("views", nlohmann::json::array())) {
                if (v.value("orientation", std::string()) == "top") {
                    top_vid = vid_of(v);
                    top_bbox = v.value("bbox", nlohmann::json());
                }
                for (const auto& a : v.value("annotations", nlohmann::json::array()))
                    if (tann.empty() && a.value("type", std::string()) == "linear_dim") {
                        tvid = vid_of(v); tann = a.value("id", std::string());
                    }
            }
            bool tol_ok = false;
            if (!tann.empty()) {
                nlohmann::json r4;
                tol_ok = st.worker.call("drawing_set_annotation",
                               {{"doc_id", tab.drawingDocId}, {"view_id", tvid}, {"ann_id", tann},
                                {"tol_type", "symmetric"}, {"tol_upper", 0.1}, {"precision", 2},
                                {"critical", true}}, r4, err);
            }
            // Section A-A through the bore (horizontal cut on the top view), then re-fit.
            bool sec_ok = false;
            if (!top_vid.empty() && top_bbox.is_array() && top_bbox.size() == 4) {
                const double x0 = top_bbox[0].get<double>(), x1 = top_bbox[2].get<double>();
                const double cy = (top_bbox[1].get<double>() + top_bbox[3].get<double>()) * 0.5;
                nlohmann::json r5;
                sec_ok = st.worker.call(
                    "drawing_add_section",
                    {{"doc_id", tab.drawingDocId}, {"parent_view_id", top_vid},
                     {"cut_line", nlohmann::json::array({nlohmann::json::array({x0 - 6.0, cy}),
                                                         nlohmann::json::array({x1 + 6.0, cy})})},
                     {"label", "A"}, {"sheet_id", "s1"}},
                    r5, err);
                nlohmann::json r6;
                st.worker.call("drawing_arrange", {{"doc_id", tab.drawingDocId}, {"sheet_id", "s1"}},
                               r6, err);
            }
            st.refreshDrawingTab(st.activeTab);
            tab.drawNeedFit = true;
            std::printf("drawing: titleblock=%d critical_dim=%s section=%d %s\n", (int)tb_ok,
                        tann.empty() ? "none" : tann.c_str(), (int)sec_ok,
                        (tb_ok && tol_ok && sec_ok) ? "PASS" : "CHECK");
            // Deliverables: vector PDF + DXF + SVG of the same sheet.
            for (const char* fmt : {"pdf", "dxf", "svg"}) {
                const std::string out = dwgSavePath + "/mounting_plate." + fmt;
                nlohmann::json rx;
                const bool ok = st.worker.call("export_drawing",
                                               {{"doc_id", tab.drawingDocId}, {"path", out},
                                                {"format", fmt}}, rx, err);
                std::error_code ec;
                const auto bytes = std::filesystem::file_size(out, ec);
                std::printf("drawing: export %s -> %s bytes=%llu %s\n", fmt, out.c_str(),
                            ec ? 0ull : (unsigned long long)bytes,
                            (ok && !ec && bytes > 200) ? "PASS" : "CHECK");
            }
            std::fflush(stdout);
            dwgCapture = dwgSavePath + "/drawing_01_third_angle.png"; dwgSettle = kSettle; ++dwgStep;
            break;
        }
        case 3: {  // Re-lay first-angle: top view drops below the front, right view moves left
            if (!st.activeTabIsDrawing()) { st.drawingShotDone = true; break; }
            AppState::DocTab& tab = st.docTabs[st.activeTab];
            nlohmann::json r;
            const bool ok = st.worker.call("drawing_arrange",
                                           {{"doc_id", tab.drawingDocId}, {"sheet_id", "s1"},
                                            {"projection", "first"}},
                                           r, err);
            st.refreshDrawingTab(st.activeTab);
            tab.drawNeedFit = true;
            double front_y = 0, top_y = 0;
            if (ok && r.contains("drawing"))
                for (const auto& v : r["drawing"]["sheets"][0].value("views", nlohmann::json::array())) {
                    const auto& bb = v.value("bbox", nlohmann::json());
                    if (!bb.is_array() || bb.size() != 4) continue;
                    const double cy = (bb[1].get<double>() + bb[3].get<double>()) * 0.5;
                    if (v.value("orientation", std::string()) == "front") front_y = cy;
                    if (v.value("orientation", std::string()) == "top") top_y = cy;
                }
            std::printf("drawing: first-angle arrange ok=%d top_below_front=%d %s\n", (int)ok,
                        (int)(top_y < front_y), (ok && top_y < front_y) ? "PASS" : "CHECK");
            std::fflush(stdout);
            dwgCapture = dwgSavePath + "/drawing_02_first_angle.png"; dwgSettle = kSettle; ++dwgStep;
            break;
        }
        case 4: {  // Also inspect the actual lettering at drafting scale.
            if (!st.activeTabIsDrawing()) { st.drawingShotDone = true; break; }
            auto& tab = st.docTabs[st.activeTab];
            if (tab.drawFetching || tab.drawNeedFit) return;
            const auto& sheet = tab.drawingDoc.at("sheets").at(0);
            for (const auto& v : sheet.at("views")) {
                if (v.value("orientation", "") != "top") continue;
                const auto& bb = v.at("bbox");
                const float cx = tab.drawPanX + sheet.at("size_mm")[0].get<float>() * tab.drawZoom / 2;
                const float cy = tab.drawPanY - sheet.at("size_mm")[1].get<float>() * tab.drawZoom / 2;
                tab.drawZoom *= 3.2f;
                tab.drawPanX = cx - ((bb[0].get<float>() + bb[2].get<float>()) / 2 + 6) * tab.drawZoom;
                tab.drawPanY = cy + (bb[1].get<float>() + bb[3].get<float>()) / 2 * tab.drawZoom;
                dwgCapture = dwgSavePath + "/drawing_03_callouts.png";
                dwgSettle = kSettle;
                break;
            }
            ++dwgStep;
            break;
        }
        default:
            st.drawingShotDone = true;
            std::printf("drawing: scenario complete\n"); std::fflush(stdout);
            break;
    }
}

// ---------- workspaces scenario (CHUDWARE_SHOT=workspaces) ----------
// Cycles all 8 workspace tabs (Model, Drawing, Simulate, Electronics, Manufacture, PLM,
// PartsLibrary, AI), letting the frame settle for kSettle frames after each switch, then
// capturing one PNG per workspace. Validates that the workspace routing switch produces a
// distinct non-blank frame for each tab.
void ScenarioRunner::runWorkspaces(AppState& st) {
    if (!st.wantWorkspace || st.workspaceShotDone) return;
    if (!st.workerStarted || st.frame < 5) return;

    if (!wsDirReady) {
        wsDirReady = true;
        const char* repo = std::getenv("CHUDWARE_REPO");
        std::string base  = repo ? std::string(repo) : std::string(".");
        wsSavePath = base + "/scratch/workspace_shots";
        std::error_code ec;
        std::filesystem::create_directories(wsSavePath, ec);
    }

    const int kSettle = 6;  // frames to wait after switching workspace before capturing

    // Drain any pending capture first.
    if (!wsCapture.empty()) return;

    if (wsSettle > 0) { --wsSettle; return; }

    // Each step: switch to a workspace, settle, capture.
    // Steps 0-7: switch + settle schedule; steps 8-15: capture; step 16: done.
    // Simpler: even steps switch+settle, odd steps capture (interleaved via wsSettle).
    using WS = AppState::Workspace;
    struct WSEntry { WS ws; const char* name; };
    static constexpr WSEntry kWS[] = {
        { WS::Model,        "01_model"        },
        { WS::Drawing,      "02_drawing"      },
        { WS::Simulate,     "03_simulate"     },
        { WS::Electronics,  "04_electronics"  },
        { WS::Manufacture,  "05_manufacture"  },
        { WS::PLM,          "06_plm"          },
        { WS::PartsLibrary, "07_parts_library"},
        { WS::AI,           "08_ai"           },
    };
    constexpr int kCount = (int)(sizeof(kWS) / sizeof(kWS[0]));

    if (wsStep < kCount) {
        // Switch workspace and schedule a settle + capture.
        st.activeWorkspace = kWS[wsStep].ws;
        std::printf("workspaces: switching to %s (step %d)\n", kWS[wsStep].name, wsStep);
        std::fflush(stdout);
        // Manufacture now shares the normal native viewport and integrated pinned column,
        // so the workspace sweep exercises the real layout without a shot-only CAM window.
        wsCapture = wsSavePath + "/workspace_" + kWS[wsStep].name + ".png";
        wsSettle  = kSettle;
        ++wsStep;
    } else {
        // All workspaces captured — restore Model and finish.
        st.activeWorkspace = WS::Model;
        st.workspaceShotDone = true;
        std::printf("workspaces: scenario complete (%d captures)\n", kCount);
        std::fflush(stdout);
    }
}

// ---------- motion scenario (CHUDWARE_SHOT=motion) ----------
// Kinematic motion study end-to-end. Steps:
//   0: Build two parts (base box + arm box), author them as AICM files.
//   1: new_assembly, insert both components.
//   2: Add a plane-distance mate between two faces (the motion driver mate).
//   3: Wait for engine readiness, create and configure a Motion study in Simulate.
//      Capture motion_t0.png (the setup/tree view before solve).
//   4: Dispatch the async motion study once; 5: wait for its completed trajectory.
//      Capture motion_t1.png (frame 0, bodies at start pose).
//   6: Advance to mid-frame via applyMotionFramePublic, capture motion_t2.png.
//      Bodies MUST be at a different position from t1 to prove live playback.
//
// Requires a real assembly with a drivable mate. Setup/solve failures stop the scenario
// explicitly; a captured setup image is not evidence of a completed motion run.
void ScenarioRunner::runMotion(AppState& st) {
    if (!st.wantMotion || st.motionShotDone) return;
    if (!st.workerStarted || st.frame < 5) return;

    if (!mtDirReady) {
        mtDirReady = true;
        const char* repo = std::getenv("CHUDWARE_REPO");
        std::string base = repo ? std::string(repo) : std::string(".");
        mtSavePath = base + "/scratch/motion_shots";
        std::error_code ec;
        std::filesystem::create_directories(mtSavePath, ec);
        mtBasePath = base + "/scratch/motion_shots/motion_base.step+";
        mtArmPath  = base + "/scratch/motion_shots/motion_arm.step+";
    }

    if (!mtCapture.empty()) return;   // wait for endFrame to consume the capture
    if (mtSettle > 0) { --mtSettle; return; }

    const int kSettle = 6;

    // Helper: author a part via raw worker calls (same pattern as the asm scenario).
    // doc_new -> doc_apply_ops -> doc_save (step+) -> doc_close. The saved path is then
    // handed to insertComponent by the assembly step.
    auto makePart = [&](const char* name, const nlohmann::json& ops,
                        const std::string& outPath) -> bool {
        nlohmann::json res; std::string err;
        if (!st.worker.call("doc_new", {{"kind","part"},{"name",name}}, res, err)) {
            std::printf("motion: doc_new(%s) FAILED: %s\n", name, err.c_str()); std::fflush(stdout);
            return false;
        }
        std::string did = res.value("doc_id", std::string());
        int rev = res.value("revision", 0);
        nlohmann::json ap2;
        if (!st.worker.call("doc_apply_ops",
                {{"doc_id",did},{"base_revision",rev},{"ops",ops}}, ap2, err)) {
            std::printf("motion: doc_apply_ops(%s) FAILED: %s\n", name, err.c_str()); std::fflush(stdout);
            return false;
        }
        nlohmann::json sv;
        if (!st.worker.call("doc_save", {{"doc_id",did},{"path",outPath}}, sv, err)) {
            std::printf("motion: doc_save(%s) FAILED: %s\n", name, err.c_str()); std::fflush(stdout);
            return false;
        }
        nlohmann::json cl;
        st.worker.call("doc_close", {{"doc_id",did}}, cl, err);
        return true;
    };

    switch (mtStep) {
        case 0: {
            // Author base box (60x40x10mm) and arm box (10x10x50mm) parts.
            std::printf("motion: authoring base + arm parts\n"); std::fflush(stdout);
            auto dim = [](double v) { return nlohmann::json{{"value",v},{"expr",nullptr}}; };
            nlohmann::json baseOps = nlohmann::json::array();
            baseOps.push_back({{"op","add_feature"},{"feature",{
                {"type","box"},{"name","Base"},{"suppressed",false},
                {"params",{{"length",dim(60)},{"width",dim(40)},{"height",dim(10)},
                           {"centered",true}}},{"refs",nlohmann::json::object()}}}});
            nlohmann::json armOps = nlohmann::json::array();
            armOps.push_back({{"op","add_feature"},{"feature",{
                {"type","box"},{"name","Arm"},{"suppressed",false},
                {"params",{{"length",dim(10)},{"width",dim(10)},{"height",dim(50)},
                           {"centered",true}}},{"refs",nlohmann::json::object()}}}});
            bool okB = makePart("base", baseOps, mtBasePath);
            bool okA = makePart("arm",  armOps,  mtArmPath);
            std::printf("motion: parts authored base=%d arm=%d\n", (int)okB, (int)okA);
            std::fflush(stdout);
            if (!okB || !okA) { st.motionShotDone = true; break; }  // can't proceed without parts
            mtSettle = 2; ++mtStep; break;
        }
        case 1: {
            // Insert both components in one revision-safe operation. The base is grounded;
            // the arm starts 60 mm above it and remains free for the dimensional mate.
            std::string err;
            if (!st.docMirror.newAssembly(st.worker, err)) {
                std::printf("motion: new_assembly FAILED: %s\n", err.c_str());
                std::fflush(stdout);
                st.motionShotDone = true;
                break;
            }
            mtAsmDoc = st.docMirror.docId();
            nlohmann::json off = nlohmann::json::array(
                {1,0,0,0, 0,1,0,0, 0,0,1,60, 0,0,0,1});
            nlohmann::json ops = nlohmann::json::array({
                {{"op","asm_insert_component"},{"source",{{"path",mtBasePath}}},
                 {"name","Ground"},{"fixed",true}},
                {{"op","asm_insert_component"},{"source",{{"path",mtArmPath}}},
                 {"name","Arm"},{"fixed",false},{"transform",off}},
            });
            auto r = st.docMirror.applyOps(st.worker, ops);
            mtK1 = r.id_map.value("$0", std::string());
            mtK2 = r.id_map.value("$1", std::string());
            if (!r.ok || mtK1.empty() || mtK2.empty()) {
                std::printf("motion: component insert FAILED: %s\n",
                            r.error_message.c_str());
                std::fflush(stdout);
                st.motionShotDone = true;
                break;
            }
            if (!r.aicm_path.empty()) {
                std::string le;
                st.loadDocMesh(r.aicm_path, le);
            }
            std::printf("motion: assembly %s, base=%s arm=%s\n",
                        mtAsmDoc.c_str(), mtK1.c_str(), mtK2.c_str());
            std::fflush(stdout);
            st.yaw = 25; st.pitch = 18; st.zoom = 1.0f;
            mtSettle = kSettle; ++mtStep; break;
        }
        case 2: {
            // A resolved plane-distance mate is a proven drivable DOF. Selectors are
            // expressed in each centered component's local geometry coordinates.
            nlohmann::json baseFace = {
                {"kind","face"},{"centroid",nlohmann::json::array({0.0,0.0,5.0})}};
            nlohmann::json armFace = {
                {"kind","face"},{"centroid",nlohmann::json::array({0.0,0.0,25.0})}};
            nlohmann::json refs = nlohmann::json::array({
                {{"component",mtK1},{"selector",baseFace}},
                {{"component",mtK2},{"selector",armFace}},
            });
            nlohmann::json ops = nlohmann::json::array({{
                {"op","asm_add_mate"},
                {"mate",{{"type","distance"},
                         {"value",{{"value",60.0},{"expr",nullptr}}},
                         {"align","aligned"},{"suppressed",false},{"refs",refs}}}
            }});
            auto r = st.docMirror.applyOps(st.worker, ops);
            const std::string mateId = r.id_map.value("$0", std::string());
            if (!r.ok || mateId.empty()) {
                std::printf("motion: distance mate FAILED: %s\n",
                            r.error_message.c_str());
                std::fflush(stdout);
                st.motionShotDone = true;
                break;
            }
            if (!r.aicm_path.empty()) {
                std::string le;
                st.loadDocMesh(r.aicm_path, le);
            }
            std::printf("motion: distance mate %s added base=%s arm=%s\n",
                        mateId.c_str(), mtK1.c_str(), mtK2.c_str());
            std::fflush(stdout);
            mtSettle = kSettle; ++mtStep; break;
        }
        case 3: {
            // Daemon bootstrap/snapshot RPCs can still be active after the viewport has
            // settled. newStudy rejects a busy engine; a frame delay is not readiness.
            if (st.rpc.busy()) return;
            if (!st.simManager) {
                std::printf("motion: FAILED — no Simulation Manager for the assembly\n");
                std::fflush(stdout);
                st.motionShotDone = true;
                break;
            }
            st.activeWorkspace = AppState::Workspace::Simulate;
            st.leftPaneTab     = AppState::LP_Simulation;
            mtStudiesBefore = st.simManager->studyCount();
            st.simManager->handleCommand(st, "sim_new_motion");
            mtStep = 31; break;
        }
        case 31: {
            if (st.rpc.busy()) return;
            if (!st.simManager || st.simManager->studyCount() != mtStudiesBefore + 1) {
                std::printf("motion: FAILED — Motion study was not created: %s\n",
                            st.status.c_str());
                std::fflush(stdout);
                st.motionShotDone = true;
                break;
            }
            st.simManager->configureActiveMotion(st, 60.0f, 100.0f, 24);
            std::printf("motion: Motion study created\n"); std::fflush(stdout);
            mtCapture = mtSavePath + "/motion_t0.png";
            mtSettle = kSettle; mtStep = 4; break;
        }
        case 4: {
            // Dispatch once; the following step waits for the async result.
            if (st.rpc.busy()) return;
            if (st.simManager)
                st.simManager->handleCommand(st, "sim_run");
            ++mtStep;
            break;
        }
        case 5: {
            if (st.rpc.busy()) return;
            mtRunOk = st.simManager && st.simManager->motionHasResult();
            std::printf("motion: sim_run complete, hasResult=%d, frames=%d\n",
                        (int)mtRunOk, mtRunOk ? st.simManager->motionFrameCount() : 0);
            std::fflush(stdout);
            if (!mtRunOk) {
                std::printf("motion: FAILED — no completed trajectory: %s\n", st.status.c_str());
                std::fflush(stdout);
                st.motionShotDone = true;
                break;
            }
            // Capture the completed trajectory's start pose.
            mtCapture = mtSavePath + "/motion_t1.png";
            mtSettle  = kSettle; ++mtStep; break;
        }
        case 6: {
            // Advance to mid-frame and capture. Bodies must differ from t1 to prove live playback.
            if (mtRunOk && st.simManager) {
                const int nFrames = st.simManager->motionFrameCount();
                const int mid     = nFrames / 2;
                std::printf("motion: advancing to mid-frame %d/%d\n", mid, nFrames);
                std::fflush(stdout);
                st.simManager->applyMotionFramePublic(st, mid);
                mtSettle = kSettle;
            } else {
                std::printf("motion: PARTIAL — solve did not produce frames; t2 same as t1\n");
                std::fflush(stdout);
            }
            mtCapture = mtSavePath + "/motion_t2.png";
            mtDone = true;
            ++mtStep; break;
        }
        case 7: {  // CHUDWARE_SHOT_ANIMATE=<folder>: the solved motion as a video
            const char* folder = std::getenv("CHUDWARE_SHOT_ANIMATE");
            simanim::Film film;
            if (folder && *folder) {
                std::string why = "nothing to export";
                simanim::FilmOptions options;
                if (!st.simManager->resultFilm(st, film) ||
                    !simanim::startFilm(st, film, options, std::string(folder) + "/motion.mp4", why))
                    std::printf("motion: FAILED export: %s\n", why.c_str());
            }
            ++mtStep; break;
        }
        case 8:
            if (!simanim::filmRunning()) ++mtStep;
            break;
        default:
            st.motionShotDone = true;
            std::printf("motion: scenario complete (runOk=%d)\n", (int)mtRunOk);
            std::fflush(stdout);
            break;
    }
}

// ---------- topology optimization scenario (CHUDWARE_SHOT=topology) ----------
namespace {

constexpr double kTopoNaN = std::numeric_limits<double>::quiet_NaN();

double topoNow() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// A positive number from the environment (seconds), else the fallback.
double topoEnvSeconds(const char* name, double fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    char* end = nullptr;
    const double d = std::strtod(v, &end);
    return (end != v && std::isfinite(d) && d > 0.0) ? d : fallback;
}

// A numeric field, NaN when absent or not a number (never a silent default).
double topoNum(const nlohmann::json& o, const char* key) {
    if (!o.is_object()) return kTopoNaN;
    auto it = o.find(key);
    if (it == o.end() || !it->is_number()) return kTopoNaN;
    return it->get<double>();
}

std::string topoText(const nlohmann::json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_null()) return std::string();
    return v.dump();
}

const char* topoOutcomeName(ui::topology::Outcome o) {
    using O = ui::topology::Outcome;
    switch (o) {
        case O::Failed:         return "failed";
        case O::Cancelled:      return "cancelled";
        case O::Converged:      return "converged";
        case O::IterationLimit: return "iteration_limit";
        case O::Infeasible:     return "infeasible";
        case O::NotConverged:   return "not_converged";
        case O::Inconsistent:   return "inconsistent";
    }
    return "unknown";
}

}  // namespace

void ScenarioRunner::topoFail(const std::string& code, const std::string& detail) {
    std::printf("topology: FAILED [%s] %s\n", code.c_str(), detail.c_str());
    std::fflush(stdout);
    topoReport["ok"] = false;
    topoReport["failure"] = {{"code", code}, {"detail", detail}, {"step", topoStep}};
    topoFailed = true;
    topoDone = true;
    topoShotQueued.clear();
    topoCapture = topoSavePath + "/topology_FAILED.png";
}

void ScenarioRunner::topoWriteReport() {
    if (topoFailed) topoReport["ok"] = false;
    std::error_code ec;
    std::filesystem::create_directories(topoSavePath, ec);
    const std::string path = topoSavePath + "/topology_report.json";
    std::ofstream out(path, std::ios::trunc);
    out << topoReport.dump(2) << '\n';
    out.close();
    if (!out) {
        std::printf("topology: FAILED [report_write] could not write %s\n", path.c_str());
        topoFailed = true;
    } else {
        std::printf("topology: report -> %s ok=%d\n", path.c_str(),
                    (int)topoReport.value("ok", false));
    }
    std::fflush(stdout);
}

// Checks one retained run record honestly: the computation finished, the response is finite at
// the final design, the flags agree with each other and the final volume honours the budget it
// claims to satisfy. Non-convergence (iteration limit) is reported, not hidden and not failed.
bool ScenarioRunner::topoVerifyRun(const nlohmann::json& run, const std::string& tag,
                                   std::string& why) {
    namespace topo = ui::topology;
    if (!run.is_object() || !run.contains("result") || !run["result"].is_object()) {
        why = "the study holds no run record with a result";
        return false;
    }
    const nlohmann::json& r = run["result"];
    const topo::OutcomeSummary o = topo::classifyResult(r);
    const nlohmann::json sum = r.value("summary", nlohmann::json::object());
    const nlohmann::json settings = run.value("settings", nlohmann::json::object());
    const double objB = topoNum(sum, "objective_baseline");
    double objF = topoNum(sum, "objective_final");
    if (!std::isfinite(objF)) objF = topoNum(sum, "objective");
    const double vf = topoNum(sum, "volume_fraction_final");
    double target = topoNum(sum, "volume_fraction_target");
    if (!std::isfinite(target)) target = topoNum(settings, "volume_fraction");
    const double iters = topoNum(sum, "iterations");
    const double massF = topoNum(sum, "mass_final_g");

    nlohmann::json entry = {
        {"tag", tag},
        {"run_id", run.value("run_id", std::string())},
        {"method", r.value("method", std::string())},
        {"physics", r.value("physics", std::string())},
        {"formulation", r.value("formulation", std::string())},
        {"ok", o.computationOk},
        {"converged", o.converged},
        {"feasibility_reported", o.feasibilityReported},
        {"feasible", o.feasible},
        {"termination", o.termination},
        {"outcome", topoOutcomeName(o.outcome)},
        {"headline", o.headline},
        {"detail", o.detail},
        {"objective", sum.value("objective", nlohmann::json())},
        {"objective_units", sum.value("objective_units", nlohmann::json())},
        {"volume_phase", sum.value("volume_phase", nlohmann::json())},
        {"convergence_criterion", sum.value("convergence_criterion", nlohmann::json())},
    };
    auto putNum = [&](const char* k, double v) {
        entry[k] = std::isfinite(v) ? nlohmann::json(v) : nlohmann::json();
    };
    putNum("objective_baseline", objB);
    putNum("objective_final", objF);
    putNum("volume_fraction_final", vf);
    putNum("volume_fraction_target", target);
    putNum("iterations", iters);
    putNum("mass_final_g", massF);
    putNum("max_constraint_violation", o.maxViolation);
    if (r.contains("artifacts") && r["artifacts"].is_object()) {
        nlohmann::json keys = nlohmann::json::array();
        for (auto it = r["artifacts"].begin(); it != r["artifacts"].end(); ++it)
            keys.push_back(it.key());
        entry["artifacts"] = keys;
    }
    topoReport["runs"].push_back(entry);
    std::printf("topology: run[%s] %s method=%s ok=%d converged=%d feasible=%s termination=%s "
                "objective %g -> %g, volume %g (target %g), iterations %g — %s\n",
                tag.c_str(), entry["run_id"].get<std::string>().c_str(),
                entry["method"].get<std::string>().c_str(), (int)o.computationOk,
                (int)o.converged,
                o.feasibilityReported ? (o.feasible ? "yes" : "no") : "not-reported",
                o.termination.c_str(), objB, objF, vf, target, iters, o.headline.c_str());
    std::fflush(stdout);

    if (!o.computationOk) {
        std::string err = topoText(r.value("error", nlohmann::json()));
        if (err.empty()) err = topoText(r.value("termination_detail", nlohmann::json()));
        why = "the solver reported ok=false: " + (err.empty() ? o.detail : err);
        return false;
    }
    if (o.outcome == topo::Outcome::Cancelled) { why = "the run was cancelled"; return false; }
    if (o.outcome == topo::Outcome::Inconsistent) {
        why = "the result contradicts itself: " + o.detail;
        return false;
    }
    if (!std::isfinite(objB) || !std::isfinite(objF)) {
        why = "objective baseline/final is not finite";
        return false;
    }
    if (!std::isfinite(vf) || vf < 0.0 || vf > 1.0) {
        why = "final volume fraction is missing or outside [0,1]";
        return false;
    }
    if (!std::isfinite(iters) || iters < 1.0) {
        why = "the result reports no optimization iteration";
        return false;
    }
    // History: one iteration axis, every series the same length, finite samples only.
    const nlohmann::json hist = r.value("history", nlohmann::json::object());
    if (!hist.contains("iteration") || !hist["iteration"].is_array() ||
        hist["iteration"].empty()) {
        why = "the result carries no iteration history";
        return false;
    }
    const size_t nHist = hist["iteration"].size();
    for (auto it = hist.begin(); it != hist.end(); ++it) {
        if (!it->is_array()) continue;
        if (it->size() != nHist) {
            why = "history series '" + it.key() + "' length differs from the iteration axis";
            return false;
        }
        // The iteration axis and the objective trace must be finite everywhere; other series may
        // carry null for "not evaluated at this iterate" (JSON has no NaN), never a non-number.
        const bool strict = it.key() == "iteration" || it.key() == "objective";
        for (const auto& v : *it) {
            if (v.is_null() && !strict) continue;
            if (!v.is_number() || !std::isfinite(v.get<double>())) {
                why = "history series '" + it.key() + "' holds a non-finite sample";
                return false;
            }
        }
    }
    if (r.contains("constraints") && r["constraints"].is_array()) {
        for (const auto& c : r["constraints"]) {
            for (const char* k : {"value", "limit", "violation"}) {
                const double v = topoNum(c, k);
                if (!std::isfinite(v)) {
                    why = "constraint '" + c.value("name", std::string("?")) + "' has non-finite " + k;
                    return false;
                }
            }
        }
    }
    if (o.feasibilityReported && !o.feasible) {
        why = "the final design violates its constraints (max violation " +
              std::to_string(o.maxViolation) + ")";
        return false;
    }
    // A feasible claim must agree with the measured final volume of the budgeted phase.
    if (o.feasible && std::isfinite(target) && vf > target * 1.05 + 1e-3) {
        why = "feasible is claimed but the final volume fraction " + std::to_string(vf) +
              " exceeds the target " + std::to_string(target);
        return false;
    }
    if (!o.converged)
        std::printf("topology: run[%s] NOTE not converged (%s): %s\n", tag.c_str(),
                    o.termination.c_str(), o.detail.c_str());
    std::fflush(stdout);
    return true;
}

// Steps (each capture is preceded by a settle so panels lay out before the readback):
//   0 design domain: new part, 120x40x40 mm box, resolve its six faces
//   1 Simulate workspace + Topology ribbon tab; 2 wait for the native capability matrix,
//     choose SIMP + a second structural method, capture the ribbon and the "+ New Study" picker
//   3 sim_new_topology, picked fixture (-X) / force (+X) / preserve (bottom) faces
//   4 configure: 500 N -Z force, 4 mm preserve band, exclude keep-out box, PLA, 5 mm tet4
//     mesh, SIMP compliance at 35 % solid, FDM 0.4 preset and bottom bed face; capture Regions
//   5..7 Boundaries / Manufacturing / Method captures
//   8..9 Run SIMP, wait, verify, capture the result
//   10..12 switch to the second method (selectCombination), run, verify, capture the result
//   13 compare the two retained runs, capture
//   14 save .step+, reopen a copy through the engine, verify the retained runs + artifacts
//   15 thermal study: picked fixture + real heat loads, capture the boundary editor (no run)
//   16 flow study: inlet/outlet + picked wall, capture the boundary editor (no run)
//   17..18 reselect the structural study, comparison view, final capture
void ScenarioRunner::runTopology(AppState& st) {
    namespace topo = ui::topology;
    if (!topoInit) {
        topoInit = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        topoWant = st.shot && mode && std::strcmp(mode, "topology") == 0;
        if (topoWant) {
            topoReport = {{"scenario", "topology"}, {"ok", false},
                          {"captures", nlohmann::json::array()},
                          {"runs", nlohmann::json::array()}};
        }
    }
    if (!topoWant || topoDone) return;
    if (!st.workerStarted || st.frame < 5) return;
    if (!topoDirReady) {
        topoDirReady = true;
        const char* repo = std::getenv("CHUDWARE_REPO");
        const std::string base = repo ? std::string(repo) : std::string(".");
        topoSavePath = base + "/scratch/topology_shots";
        std::error_code ec;
        std::filesystem::create_directories(topoSavePath, ec);
    }
    if (!topoCapture.empty()) return;  // endFrame consumes it
    if (topoSettle > 0) { --topoSettle; return; }
    if (!topoShotQueued.empty()) {
        topoCapture = topoShotQueued;
        topoShotQueued.clear();
        return;
    }

    const int kSettle = 8;
    const double kCapsTimeoutS = topoEnvSeconds("CHUDWARE_TOPOLOGY_CAPS_TIMEOUT_S", 90.0);
    const double kRunTimeoutS  = topoEnvSeconds("CHUDWARE_TOPOLOGY_RUN_TIMEOUT_S", 1800.0);
    auto shoot = [&](const std::string& name, int settle) {
        topoShotQueued = topoSavePath + "/" + name;
        topoSettle = settle;
    };
    // Face selector of a resolved role, with the viewport identity the wash highlight uses.
    auto faceSel = [&](const char* role) {
        nlohmann::json sel = topoFaces[role]["sel"];
        sel["_pick"] = {{"body", 1}, {"topo", topoFaces[role]["tid"]}};
        return sel;
    };
    // Human route: the face lands in st.selection exactly as a viewport click resolves it.
    auto pickFace = [&](const char* role) {
        st.selection.clear();
        core::SelItem it;
        it.hit.body_id = 1;
        it.hit.kind = render::PickKind::Face;
        it.hit.topo_id = topoFaces[role]["tid"].get<uint32_t>();
        it.selector = topoFaces[role]["sel"].dump();
        it.pending_resolve = false;
        st.selection.mutableItems().push_back(it);
    };
    auto lastEntryHasFaces = [](const nlohmann::json& arr) {
        return arr.is_array() && !arr.empty() && arr.back().is_object() &&
               arr.back().contains("faces") && arr.back()["faces"].is_array() &&
               !arr.back()["faces"].empty();
    };
    // validateTopology over the selected study; blocking issues fail the scenario by name.
    auto validateActive = [&](const char* code) -> bool {
        const nlohmann::json study = st.simManager->activeTopologyStudy();
        const auto issues = topo::validateTopology(
            study.value("topology", nlohmann::json::object()), st.simManager->topologyCapabilities(),
            study);
        std::string blocking;
        for (const auto& is : issues) {
            const bool block = is.severity == topo::Severity::Blocking;
            std::printf("topology: %s issue [%s] %s\n", block ? "BLOCKING" : "warning",
                        is.key.c_str(), is.message.c_str());
            if (block) blocking += (blocking.empty() ? "" : "; ") + is.message;
        }
        std::fflush(stdout);
        if (!blocking.empty()) { topoFail(code, blocking); return false; }
        return true;
    };
    // Steps 9/12: wait for the run sim_run started; verify it and capture the result.
    auto waitRun = [&](const std::string& tag, const std::string& shotName) {
        SimManager* sm = st.simManager;
        const double elapsed = topoNow() - topoWaitStart;
        if (sm->topologyRunActive()) {
            topoIdleFrames = 0;
            if (elapsed > kRunTimeoutS) {
                topoFail("run_" + tag + "_timeout",
                         "no result after " + std::to_string((int)elapsed) + " s: " + st.status);
                return;
            }
            if (!topoProgressShot && elapsed > 3.0) {  // Run/Cancel/progress panel mid-solve
                topoProgressShot = true;
                topoCapture = topoSavePath + "/topology_run_" + tag + "_progress.png";
            }
            return;
        }
        if (sm->topologyRunCount() <= topoRunsBefore) {
            // Neither running nor finished: give the launch a moment, then it was refused.
            if (st.rpc.busy() || ++topoIdleFrames < 30) return;
            topoFail("run_" + tag + "_not_started", "sim_run appended no run: " + st.status);
            return;
        }
        const nlohmann::json run = sm->activeTopologyResult();
        static double dfamWaitStart = 0.0;
        if (dfamWaitStart == 0.0) {
            std::string why;
            if (!topoVerifyRun(run, tag, why)) {
                topoFail("run_" + tag + "_invalid", why);
                return;
            }
        }
        const auto result = run.value("result", nlohmann::json::object());
        const auto manufacturing = result.value("manufacturing", nlohmann::json::object());
        const auto dfam = manufacturing.value("dfam", nlohmann::json::object());
        const auto artifacts = result.value("artifacts", nlohmann::json::object());
        if (!manufacturing.value("geometry_valid", false)) {
            // No validated geometry: no surface to print or check, so DFAM is never queued.
            // The SIMP run is the scenario's reference print run and must validate.
            if (tag == "simp") {
                topoFail("run_simp_geometry", "the SIMP reconstruction was not validated: " +
                                                  manufacturing.dump());
                return;
            }
            if (dfam.value("checked", false) || artifacts.contains("surface_print_stl")) {
                topoFail("run_" + tag + "_unvalidated_print",
                         "an unvalidated reconstruction produced print evidence: " +
                             manufacturing.dump());
                return;
            }
            topoReport["print_checks"][tag] = {{"geometry_valid", false},
                                               {"surface_print_stl", false},
                                               {"dfam", dfam}};
            std::printf("topology: run[%s] geometry not validated: no print surface, DFAM not run\n",
                        tag.c_str());
            topoRunIds.push_back(run.value("run_id", std::string()));
            std::printf("topology: run[%s] verified in %.1f s\n", tag.c_str(), elapsed);
            std::fflush(stdout);
            sm->handleCommand(st, "sim_results");
            shoot(shotName, kSettle * 2);
            ++topoStep;
            return;
        }
        if (!dfam.value("checked", false)) {
            const std::string error = dfam.value("error", std::string());
            if (!error.empty()) {
                topoFail("run_" + tag + "_dfam_unavailable", "DFAM check could not run: " + error);
                return;
            }
            if (dfamWaitStart == 0.0) dfamWaitStart = topoNow();
            if (topoNow() - dfamWaitStart > 125.0)
                topoFail("run_" + tag + "_dfam_timeout",
                         "DFAM was not checked: " + manufacturing.dump());
            return;
        }
        dfamWaitStart = 0.0;
        if (!artifacts.contains("surface_print_stl")) {
            topoFail("run_" + tag + "_print_surface", "surface_print_stl was not produced");
            return;
        }
        bool hasOverhang = false;
        const auto arrays = artifacts.value("overlay_aicm", nlohmann::json::object())
                                     .value("arrays", nlohmann::json::array());
        for (const auto &field : arrays)
            hasOverhang |= field.value("name", std::string()) == "overhang";
        if (!hasOverhang) {
            topoFail("run_" + tag + "_overhang", "the viewport overlay does not offer overhang");
            return;
        }
        topoReport["print_checks"][tag] = {
            {"surface_print_stl", true}, {"overhang", true}, {"dfam", dfam}};
        std::printf("topology: run[%s] surface_print_stl=present overlay.overhang=offered "
                    "manufacturing.dfam.checked=true passed=%d\n",
                    tag.c_str(), (int)dfam.value("passed", false));
        topoRunIds.push_back(run.value("run_id", std::string()));
        std::printf("topology: run[%s] verified in %.1f s\n", tag.c_str(), elapsed);
        std::fflush(stdout);
        sm->handleCommand(st, "sim_results");
        shoot(shotName, kSettle * 2);
        ++topoStep;
    };
    auto launchRun = [&](const char* tag) {
        if (st.rpc.busy()) return;  // the setup edit is still persisting
        topoRunsBefore = st.simManager->topologyRunCount();
        st.simManager->handleCommand(st, "sim_run");
        topoWaitStart = topoNow();
        topoIdleFrames = 0;
        topoProgressShot = false;
        std::printf("topology: run[%s] launched (%d retained runs before)\n", tag, topoRunsBefore);
        std::fflush(stdout);
        ++topoStep;
    };

    if (topoStep > 0 && !st.simManager) {
        topoFail("no_sim_manager", "the active document has no Simulation manager");
        return;
    }

    // The SIMP result is shown coloured by the unsupported-overhang scalar (the run's auto-show
    // picks the active field); the BESO run gets the previous field back.
    static std::string topoFieldBeforePrint;
    switch (topoStep) {
        case 0: {  // design domain
            std::string err;
            if (!st.docMirror.newPart(st.worker, err)) { topoFail("new_part", err); return; }
            auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
            nlohmann::json ops = nlohmann::json::array();
            ops.push_back({{"op", "add_feature"}, {"feature", {
                {"type", "box"}, {"name", "DesignDomain"},
                {"params", {{"length", dim(120.0)}, {"width", dim(40.0)}, {"height", dim(40.0)}}},
                {"centered", true}}}});
            auto r = st.docMirror.applyOps(st.worker, ops);
            if (!r.ok) { topoFail("design_domain", r.error_message); return; }
            if (!r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
            // Resolve the six box faces and classify them by centroid.
            // Minimised keys per role: cx, -cx, cz, -cz (minX, maxX, minZ, maxZ).
            double ext[4] = {1e30, 1e30, 1e30, 1e30};
            const char* roles[4] = {"min_x", "max_x", "min_z", "max_z"};
            int faces = 0;
            topoFaces = nlohmann::json::object();
            for (uint32_t tid = 1; tid <= 24; ++tid) {
                std::string se;
                const std::string s = st.docMirror.resolvePick(st.worker, 1, "face", tid, se);
                if (s.empty()) continue;
                nlohmann::json o;
                try { o = nlohmann::json::parse(s); } catch (...) { continue; }
                if (!o.contains("centroid") || !o["centroid"].is_array() || o["centroid"].size() != 3)
                    continue;
                ++faces;
                const double cx = o["centroid"][0].get<double>();
                const double cz = o["centroid"][2].get<double>();
                const double key[4] = {cx, -cx, cz, -cz};
                for (int k = 0; k < 4; ++k)
                    if (key[k] < ext[k]) {
                        ext[k] = key[k];
                        topoFaces[roles[k]] = {{"tid", tid}, {"sel", o}};
                    }
            }
            for (const char* role : roles)
                if (!topoFaces.contains(role)) {
                    topoFail("design_domain_faces",
                             "resolved " + std::to_string(faces) + " faces; no '" + role + "' face");
                    return;
                }
            std::printf("topology: design domain 120x40x40 mm rev=%d, %d faces (fixture tid %u, "
                        "load tid %u, preserve tid %u)\n", r.revision, faces,
                        topoFaces["min_x"]["tid"].get<uint32_t>(),
                        topoFaces["max_x"]["tid"].get<uint32_t>(),
                        topoFaces["min_z"]["tid"].get<uint32_t>());
            std::fflush(stdout);
            st.yaw = 35; st.pitch = 24; st.zoom = 1.0f;
            topoSettle = 3; ++topoStep;
            return;
        }
        case 1: {  // Simulate workspace, Topology ribbon tab; the capability fetch starts here
            if (!st.simManager) { topoFail("no_sim_manager", "no Simulation manager for the part"); return; }
            st.activeWorkspace = AppState::Workspace::Simulate;
            st.leftPaneTab = AppState::LP_Simulation;
            st.showRibbon = true;
            st.showSimulationTools = true;
            st.ribbonTab = AppState::RT_Topology;
            topoWaitStart = topoNow();
            ++topoStep;
            return;
        }
        case 2: {  // the native capability matrix decides the methods; nothing is assumed
            SimManager* sm = st.simManager;
            const topo::Capabilities& caps = sm->topologyCapabilities();
            if (caps.state == topo::Capabilities::State::Loading) {
                if (topoNow() - topoWaitStart > kCapsTimeoutS)
                    topoFail("capabilities_timeout", "topology_capabilities did not answer within " +
                                                         std::to_string((int)kCapsTimeoutS) + " s");
                return;
            }
            if (caps.state == topo::Capabilities::State::Unavailable) {
                topoFail("capabilities_unavailable", caps.error);
                return;
            }
            nlohmann::json matrix = nlohmann::json::array();
            for (const auto& c : caps.combinations)
                if (c.supported) matrix.push_back(c.method + "/" + c.physics);
            topoReport["capabilities_supported"] = matrix;
            std::printf("topology: capabilities ready, supported pairs: %s\n", matrix.dump().c_str());
            std::string reason;
            if (!caps.supports("simp", "structural", &reason)) {
                topoFail("structural_simp_unsupported", reason);
                return;
            }
            if (!caps.find("simp", "structural")->offersObjective("compliance")) {
                topoFail("structural_compliance_unsupported",
                         "SIMP/structural does not offer the compliance objective");
                return;
            }
            topoMethodA = "simp";
            topoMethodB.clear();
            for (const char* m : {"beso", "level_set", "ramp"})
                if (caps.supports(m, "structural")) { topoMethodB = m; break; }
            if (topoMethodB.empty()) {
                topoFail("no_second_structural_method",
                         "no BESO / level-set / RAMP structural combination is supported");
                return;
            }
            std::printf("topology: methods %s then %s\n",
                        topo::methodLabel(topoMethodA, &caps).c_str(),
                        topo::methodLabel(topoMethodB, &caps).c_str());
            std::fflush(stdout);
            st.ribbonTab = AppState::RT_Topology;
            sm->shotForcePicker = true;  // the "+ New Study" picker with its Topology entry
            shoot("topology_01_ribbon_picker.png", kSettle * 2);
            ++topoStep;
            return;
        }
        case 3: {  // new study from the ribbon command + picked fixture / load / preserve faces
            SimManager* sm = st.simManager;
            sm->shotForcePicker = false;
            if (st.rpc.busy()) return;
            topoStudiesBefore = sm->studyCount();
            sm->handleCommand(st, "sim_new_topology");
            topoStep = 31; return;
        }
        case 31: {
            SimManager* sm = st.simManager;
            if (st.rpc.busy()) return;
            if (sm->studyCount() != topoStudiesBefore + 1 || !sm->activeTopologyStudy().is_object()) {
                topoFail("new_study", "sim_new_topology created no topology study: " + st.status);
                return;
            }
            topoStudyId = sm->activeStudyId();
            st.ribbonTab = AppState::RT_Topology;
            pickFace("min_x");
            sm->handleCommand(st, "sim_fixture");
            pickFace("max_x");
            sm->handleCommand(st, "sim_load_force");
            pickFace("min_z");
            sm->handleCommand(st, "sim_topology_preserve");  // opens the Regions form
            st.selection.clear();
            std::printf("topology: study %s created; fixture/load/preserve faces picked\n",
                        topoStudyId.c_str());
            std::fflush(stdout);
            topoSettle = 4; topoStep = 4;
            return;
        }
        case 4: {  // physical setup through the shared study contract
            SimManager* sm = st.simManager;
            if (st.rpc.busy()) return;
            const topo::Capabilities& caps = sm->topologyCapabilities();
            const nlohmann::json study = sm->activeTopologyStudy();
            if (!study.is_object()) { topoFail("study_not_selected", "topology study lost"); return; }
            nlohmann::json loads = study.value("loads", nlohmann::json::array());
            nlohmann::json preserve = study.value("preserve", nlohmann::json::array());
            if (!lastEntryHasFaces(study.value("fixtures", nlohmann::json::array())) ||
                !lastEntryHasFaces(loads) || !lastEntryHasFaces(preserve)) {
                topoFail("pick_capture", "picked faces did not land in fixtures/loads/preserve: " +
                                             study.dump());
                return;
            }
            loads.back()["type"] = "force";
            loads.back()["vec"] = {0.0, 0.0, -500.0};       // N, tip load on the +X end
            preserve.back()["thickness_mm"] = 4.0;           // mounting flange stays solid
            // Keep-out above the middle of the span (cable / neighbour clearance), placed from
            // the resolved face centroids so it is right whatever the part origin: x 35..65 mm
            // from the fixed end, full width, from 26 mm above the bottom through the top.
            auto cen = [&](const char* role, int axis) {
                return topoFaces[role]["sel"]["centroid"][axis].get<double>();
            };
            const double x0 = cen("min_x", 0), yc = cen("min_x", 1);
            const double z0 = cen("min_z", 2), z1 = cen("max_z", 2);
            const nlohmann::json exclude = nlohmann::json::array({{
                {"label", "Clearance keep-out"},
                {"box_min_mm", {x0 + 35.0, yc - 21.0, z0 + 26.0}},
                {"box_max_mm", {x0 + 65.0, yc + 21.0, z1 + 1.0}}}});
            nlohmann::json t = study.value("topology", nlohmann::json::object());
            const topo::SwitchResult sw = topo::selectCombination(t, caps, topoMethodA, "structural");
            if (!sw.applied) { topoFail("method_select", sw.refusal); return; }
            for (const auto& k : sw.removedKeys) t[k] = nullptr;  // erase on merge, never send
            const topo::Combination* comb = caps.find(topoMethodA, "structural");
            t["objective"] = "compliance";
            // Solid budget over the whole domain: the BC/preserve layers (~17 %) are fixed solid
            // and the keep-out (~9 %) fixed void, so 35 % leaves real material to distribute.
            t["volume_fraction"] = 0.35;
            auto setIf = [&](const char* k, const nlohmann::json& v) {
                if (comb->offersKey(k)) t[k] = v;
            };
            setIf("max_iterations", 80);
            setIf("change_tolerance", 0.01);
            setIf("filter_radius_mm", 10.0);   // two 5 mm elements
            setIf("penalty", 3.0);
            setIf("preserve_thickness_mm", 4.0);
            t["build_direction"] = nullptr;  // bed face is the direction source
            const nlohmann::json patch = {
                {"name", "Bracket topology"},
                {"material", "pla"},
                {"mesh_order", 1},
                {"mesh_target_mm", 5.0},
                {"loads", loads},
                {"preserve", preserve},
                {"exclude", exclude},
                {"build_plate", {{"faces", nlohmann::json::array({faceSel("min_z")})},
                                   {"label", "Printer bed"}}},
                {"topology", t}};
            if (!sm->configureActiveTopology(st, patch)) {
                topoFail("configure", "configureActiveTopology refused the structural setup");
                return;
            }
            if (!sm->applyActiveTopologyPrintProcess(st, "fdm_0.4")) {
                topoFail("print_process", "the FDM 0.4 preset could not be applied");
                return;
            }
            const auto printed = sm->activeTopologyStudy();
            if (printed.value("print_process", std::string()) != "fdm_0.4" ||
                printed.value("build_plate", nlohmann::json::object())
                       .value("faces", nlohmann::json::array()).empty()) {
                topoFail("print_setup", "the preset or picked min_z bed face was not retained");
                return;
            }
            if (!validateActive("setup_blocked")) return;
            topoReport["structural_setup"] = sm->activeTopologyStudy();
            std::printf("topology: structural setup configured (SIMP, compliance, 35%% solid, "
                        "PLA, FDM 0.4, min_z bed face, 5 mm tet4)\n");
            std::fflush(stdout);
            shoot("topology_02_regions.png", kSettle * 2);
            ++topoStep;
            return;
        }
        case 5:
            st.simManager->handleCommand(st, "sim_topology_boundaries");
            shoot("topology_03_boundaries.png", kSettle * 2);
            ++topoStep;
            return;
        case 6:
            st.simManager->handleCommand(st, "sim_topology_manufacturing");
            shoot("topology_04_manufacturing.png", kSettle * 2);
            ++topoStep;
            return;
        case 7:
            st.simManager->handleCommand(st, "sim_topology_setup");
            shoot("topology_05_setup_" + topoMethodA + ".png", kSettle * 2);
            ++topoStep;
            return;
        case 8:
            if (st.activeScalarField != "overhang") {
                topoFieldBeforePrint = st.activeScalarField;
                st.activeScalarField = "overhang";
            }
            launchRun(topoMethodA.c_str());
            return;
        case 9:
            waitRun(topoMethodA, "topology_06_result_" + topoMethodA + ".png");
            return;
        case 10: {  // second method on the same setup; unsupported keys erased, never sent
            SimManager* sm = st.simManager;
            if (st.rpc.busy()) return;
            // First pass: the SIMP result (overhang field) in a tall window so the results
            // panel shows Manufacturing (DFAM) and the print-surface export rows; second pass
            // restores the window and the previous field.
            static int printShot = 0;
            if (printShot == 0) {
                glfwSetWindowSize(st.win, 1340, 2400);
                sm->handleCommand(st, "sim_results");
                shoot("topology_06b_print_" + topoMethodA + ".png", kSettle * 3);
                printShot = 1;
                return;
            }
            if (printShot == 1) {
                glfwSetWindowSize(st.win, 1340, 838);
                st.activeScalarField = topoFieldBeforePrint;
                printShot = 2;
            }
            const topo::Capabilities& caps = sm->topologyCapabilities();
            nlohmann::json t = sm->activeTopologyStudy().value("topology", nlohmann::json::object());
            const topo::SwitchResult sw = topo::selectCombination(t, caps, topoMethodB, "structural");
            if (!sw.applied) { topoFail("method_switch", sw.refusal); return; }
            const topo::Combination* comb = caps.find(topoMethodB, "structural");
            if (topoMethodB == "beso" && comb->offersKey("beso_evolution_rate"))
                t["beso_evolution_rate"] = 0.04;  // reaches 35 % well inside 80 iterations
            for (const auto& k : sw.removedKeys) t[k] = nullptr;
            std::string removed;
            for (const auto& k : sw.removedKeys) removed += (removed.empty() ? "" : ",") + k;
            if (!sm->configureActiveTopology(st, {{"topology", t}})) {
                topoFail("configure_variant", "configureActiveTopology refused " + topoMethodB);
                return;
            }
            if (!validateActive("variant_blocked")) return;
            std::printf("topology: switched to %s (objective %s -> %s, removed keys [%s])\n",
                        topoMethodB.c_str(), sw.objectiveBefore.c_str(), sw.objectiveAfter.c_str(),
                        removed.c_str());
            std::fflush(stdout);
            sm->handleCommand(st, "sim_topology_setup");
            shoot("topology_07_setup_" + topoMethodB + ".png", kSettle * 2);
            ++topoStep;
            return;
        }
        case 11:
            launchRun(topoMethodB.c_str());
            return;
        case 12:
            waitRun(topoMethodB, "topology_08_result_" + topoMethodB + ".png");
            return;
        case 13: {  // retained-run comparison from the study itself
            SimManager* sm = st.simManager;
            const nlohmann::json runs =
                sm->activeTopologyStudy().value("runs", nlohmann::json::array());
            if (!runs.is_array() || runs.size() < 2) {
                topoFail("compare_runs", "the study retains " +
                                             std::to_string(runs.is_array() ? runs.size() : 0) +
                                             " run(s); two are required");
                return;
            }
            const auto rows = topo::compareRuns(runs[runs.size() - 2], runs[runs.size() - 1]);
            nlohmann::json out = nlohmann::json::array();
            int comparable = 0;
            for (const auto& d : rows) {
                const bool finite = d.comparable && std::isfinite(d.baseline) &&
                                    std::isfinite(d.selected);
                if (finite) ++comparable;
                out.push_back({{"key", d.key}, {"label", d.label}, {"units", d.units},
                               {"baseline", std::isfinite(d.baseline) ? nlohmann::json(d.baseline)
                                                                      : nlohmann::json()},
                               {"selected", std::isfinite(d.selected) ? nlohmann::json(d.selected)
                                                                      : nlohmann::json()},
                               {"comparable", d.comparable}, {"note", d.note}});
                std::printf("topology: compare %-28s %g -> %g %s%s%s\n", d.label.c_str(),
                            d.baseline, d.selected, d.units.c_str(), d.note.empty() ? "" : " — ",
                            d.note.c_str());
            }
            std::fflush(stdout);
            topoReport["compare"] = out;
            if (comparable == 0) {
                topoFail("compare_empty", "no finite comparable metric between the two runs");
                return;
            }
            sm->handleCommand(st, "sim_topology_compare");
            shoot("topology_09_compare.png", kSettle * 2);
            ++topoStep;
            return;
        }
        case 14: {  // save, reopen an independent copy through the engine, check retention
            SimManager* sm = st.simManager;
            if (st.rpc.busy() || sm->topologyRunActive()) return;  // the run record is persisting
            const std::string savePath = topoSavePath + "/topology_bracket.step+";
            const std::string copyPath = topoSavePath + "/topology_bracket_reopen.step+";
            std::string err;
            if (!st.docMirror.save(st.worker, savePath, err)) { topoFail("save", err); return; }
            std::error_code ec;
            std::filesystem::copy_file(savePath, copyPath,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) { topoFail("save_copy", ec.message()); return; }
            nlohmann::json opened;
            if (!st.worker.call("doc_open", {{"path", copyPath}}, opened, err) ||
                !opened.is_object() || opened.contains("code")) {
                topoFail("reopen", err.empty() ? opened.dump() : err);
                return;
            }
            const std::string did = opened.value("doc_id", std::string());
            if (did.empty() || did == st.docMirror.docId()) {
                topoFail("reopen", "doc_open of the saved copy returned no independent document");
                return;
            }
            nlohmann::json list;
            const bool listed = st.worker.call("sim_study_list", {{"doc_id", did}}, list, err, 15000) &&
                                list.is_object() && !list.contains("code");
            nlohmann::json reopenedTree;
            const bool treeRead = st.worker.call("doc_tree", {{"doc_id", did}}, reopenedTree, err);
            nlohmann::json closed;
            std::string cerr;
            st.worker.call("doc_close", {{"doc_id", did}}, closed, cerr);
            if (!listed) { topoFail("reopen_studies", err.empty() ? list.dump() : err); return; }
            if (!treeRead || !reopenedTree.contains("tree")) {
                topoFail("reopen_source", err.empty() ? reopenedTree.dump() : err);
                return;
            }
            const std::string reopenedKey = topo::geometryKey(reopenedTree["tree"]);
            nlohmann::json found;
            for (const auto& s : list.value("studies", nlohmann::json::array()))
                if (s.is_object() && s.value("id", std::string()) == topoStudyId) found = s;
            if (!found.is_object() || found.value("type", std::string()) != "topology") {
                topoFail("reopen_study_missing", "study " + topoStudyId +
                                                     " is not a topology study in the reopened file");
                return;
            }
            const nlohmann::json runs = found.value("runs", nlohmann::json::array());
            for (const auto& id : topoRunIds) {
                bool present = false;
                for (const auto& r : runs)
                    if (r.is_object() && r.value("run_id", std::string()) == id.get<std::string>())
                        present = true;
                if (!present) {
                    topoFail("reopen_run_missing", "run " + id.get<std::string>() +
                                                       " was not retained by save/reopen");
                    return;
                }
            }
            int artifacts = 0;
            nlohmann::json missing = nlohmann::json::array();
            for (const auto& r : runs) {
                if (r.value("source", nlohmann::json::object())
                        .value("geometry_key", std::string()) != reopenedKey) {
                    topoFail("reopen_stale", "unchanged reopened geometry invalidated a retained run");
                    return;
                }
                const nlohmann::json arts = r.is_object() && r.contains("result")
                    ? r["result"].value("artifacts", nlohmann::json::object())
                    : nlohmann::json::object();
                if (!arts.is_object()) continue;
                for (auto it = arts.begin(); it != arts.end(); ++it) {
                    const std::string p = it->is_object() ? it->value("path", std::string())
                                                          : std::string();
                    if (p.empty()) continue;
                    ++artifacts;
                    std::error_code fe;
                    if (!std::filesystem::exists(p, fe)) missing.push_back(p);
                }
            }
            topoReport["reopen"] = {{"saved", savePath}, {"reopened_copy", copyPath},
                                    {"runs_retained", runs.size()}, {"artifacts", artifacts},
                                    {"artifacts_missing", missing},
                                    {"reopened_doc", did}, {"live_doc", st.docMirror.docId()},
                                    {"source_current", true}};
            std::printf("topology: save/reopen kept %zu run(s), %d artifact file(s), %zu missing\n",
                        runs.size(), artifacts, missing.size());
            std::fflush(stdout);
            if (!missing.empty()) {
                topoFail("artifacts_missing", "retained artifact files are gone: " + missing.dump());
                return;
            }
            topoSettle = 2; ++topoStep;
            return;
        }
        case 15: {  // thermal boundary editor on a real conduction setup (inspected, not run)
            SimManager* sm = st.simManager;
            if (st.rpc.busy()) return;
            topoStudiesBefore = sm->studyCount();
            sm->handleCommand(st, "sim_new_topology");
            topoStep = 151; return;
        }
        case 151: {
            SimManager* sm = st.simManager;
            if (st.rpc.busy()) return;
            const topo::Capabilities& caps = sm->topologyCapabilities();
            nlohmann::json cfg = topo::newTopologyConfig(caps, "thermal");
            if (cfg.empty()) { topoFail("thermal_unsupported", "no method supports thermal"); return; }
            if (sm->studyCount() != topoStudiesBefore + 1) {
                topoFail("thermal_study", "sim_new_topology created no study: " + st.status);
                return;
            }
            cfg["volume_fraction"] = 0.4;
            const nlohmann::json aluminum = {
                {"name", "Aluminum 6061-T6"}, {"E_mpa", 68900.0}, {"nu", 0.33},
                {"density_g_cm3", 2.70}, {"k_w_mk", 167.0}, {"alpha_per_k", 2.36e-5},
                {"cp_j_kgk", 896.0}};
            if (!sm->configureActiveTopology(st, {{"name", "Heat spreader topology"},
                                                  {"material", aluminum}, {"mesh_order", 1},
                                                  {"mesh_target_mm", 5.0}, {"topology", cfg}})) {
                topoFail("thermal_configure", "configureActiveTopology refused the thermal setup");
                return;
            }
            pickFace("min_x");
            sm->handleCommand(st, "sim_fixture");  // thermal physics: a temperature fixture
            st.selection.clear();
            nlohmann::json thermal =
                sm->activeTopologyStudy().value("thermal", nlohmann::json::object());
            nlohmann::json fixtures = thermal.value("fixtures", nlohmann::json::array());
            if (!lastEntryHasFaces(fixtures)) {
                topoFail("thermal_pick", "the picked face did not land in thermal.fixtures");
                return;
            }
            fixtures.back()["temperature_c"] = 25.0;
            const nlohmann::json loads = nlohmann::json::array({
                {{"faces", nlohmann::json::array({faceSel("max_x")})}, {"type", "power"},
                 {"power_w", 20.0}},
                {{"faces", nlohmann::json::array({faceSel("max_z")})}, {"type", "convection"},
                 {"h_w_m2k", 15.0},
                 {"ambient_c", 25.0}}});
            if (!sm->configureActiveTopology(
                    st, {{"thermal", {{"reference_temperature_c", 25.0},
                                      {"fixtures", fixtures}, {"loads", loads}}}})) {
                topoFail("thermal_configure", "configureActiveTopology refused the thermal BCs");
                return;
            }
            if (!validateActive("thermal_blocked")) return;
            topoReport["thermal_setup"] = sm->activeTopologyStudy();
            sm->handleCommand(st, "sim_topology_boundaries");
            std::printf("topology: thermal study: 25 C fixture (-X), 20 W (+X), h=15 convection (top)\n");
            std::fflush(stdout);
            shoot("topology_10_thermal_boundaries.png", kSettle * 2);
            topoStep = 16;
            return;
        }
        case 16: {  // flow boundary editor on a real low-Re channel setup (inspected, not run)
            SimManager* sm = st.simManager;
            if (st.rpc.busy()) return;
            topoStudiesBefore = sm->studyCount();
            sm->handleCommand(st, "sim_new_topology");
            topoStep = 161; return;
        }
        case 161: {
            SimManager* sm = st.simManager;
            if (st.rpc.busy()) return;
            const topo::Capabilities& caps = sm->topologyCapabilities();
            nlohmann::json cfg = topo::newTopologyConfig(caps, "flow");
            if (cfg.empty()) { topoFail("flow_unsupported", "no method supports flow"); return; }
            if (sm->studyCount() != topoStudiesBefore + 1) {
                topoFail("flow_study", "sim_new_topology created no study: " + st.status);
                return;
            }
            cfg["volume_fraction"] = 0.4;  // flow budgets the FLUID phase
            const nlohmann::json flow = {
                {"viscosity_pa_s", 1.0e-3}, {"density_kg_m3", 998.0},
                {"inlets", nlohmann::json::array({{{"faces", nlohmann::json::array({faceSel("min_x")})},
                                                   {"velocity_m_s", {0.001, 0.0, 0.0}}}})},
                {"outlets", nlohmann::json::array({{{"faces", nlohmann::json::array({faceSel("max_x")})},
                                                    {"pressure_pa", 0.0}}})},
                {"fluid_k_w_mk", 0.6}, {"fluid_cp_j_kgk", 4182.0}};
            if (!sm->configureActiveTopology(st, {{"name", "Coolant channel topology"},
                                                  {"mesh_order", 1}, {"mesh_target_mm", 5.0},
                                                  {"topology", cfg}, {"flow", flow}})) {
                topoFail("flow_configure", "configureActiveTopology refused the flow setup");
                return;
            }
            pickFace("max_z");
            sm->handleCommand(st, "sim_fixture");  // flow physics: a no-slip wall
            st.selection.clear();
            const nlohmann::json walls = sm->activeTopologyStudy()
                                             .value("flow", nlohmann::json::object())
                                             .value("walls", nlohmann::json::array());
            if (!lastEntryHasFaces(walls)) {
                topoFail("flow_pick", "the picked face did not land in flow.walls");
                return;
            }
            if (!validateActive("flow_blocked")) return;
            topoReport["flow_setup"] = sm->activeTopologyStudy();
            sm->handleCommand(st, "sim_topology_boundaries");
            std::printf("topology: flow study: 1 mm/s inlet (-X), 0 Pa outlet (+X), wall (top)\n");
            std::fflush(stdout);
            shoot("topology_11_flow_boundaries.png", kSettle * 2);
            topoStep = 17;
            return;
        }
        case 17: {  // back to the optimized bracket's comparison
            SimManager* sm = st.simManager;
            if (st.rpc.busy()) return;
            if (!sm->selectStudyById(st, topoStudyId)) {
                topoFail("reselect", "could not reselect study " + topoStudyId);
                return;
            }
            st.ribbonTab = AppState::RT_Topology;
            sm->handleCommand(st, "sim_topology_compare");
            topoSettle = kSettle * 2;
            ++topoStep;
            return;
        }
        default:
            topoReport["ok"] = true;
            topoDone = true;
            topoCapture = topoSavePath + "/topology_12_final.png";
            std::printf("topology: scenario complete (%s vs %s, %zu retained runs verified)\n",
                        topoMethodA.c_str(), topoMethodB.c_str(), topoRunIds.size());
            std::fflush(stdout);
            return;
    }
}

}  // namespace ui
