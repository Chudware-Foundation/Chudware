#include "sim_film.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>

#include "imgui.h"

#include "../../core/app_state.h"
#include "../../gl_compat.h"
#include "../../ui_theme.h"
#include "../anim.h"
#include "../file_dialog.h"
#include "../metrics.h"
#include "../toast.h"
#include "../widgets/kit.h"
#include "sim_common.h"
#include "util/managed_tools.h"

namespace ui::simanim {
namespace {

namespace fs = std::filesystem;

// More pixels than this and the drawing buffers (three times as wide and high) outgrow
// ordinary graphics cards; it is also what H.264 players take.
constexpr long long kMostPixels = 3840LL * 2160;

struct Job {
    Film film;
    FilmOptions options;
    Renderer renderer;
    FilmLabels labels;
    std::unique_ptr<FilmWriter> writer;
    FilmCaption caption;
    float zoom = 1.0f, pan[3] = {0, 0, 0};
    int frames = 1, drawn = 0, state = -1;

    Job(const Film& f, const FilmOptions& o, const std::string& assets)
        : film(f), options(o), labels(assets, o.width, o.height) {}

    bool prepare(std::string& why);
    void frameCamera(const std::vector<Renderer::PartMesh>& parts);
    std::vector<unsigned char> draw(int frame);
    std::vector<unsigned char> picture(const float background[3]);
};

std::unique_ptr<Job> s_job;
std::unique_ptr<Film> s_dialog;
bool s_openDialog = false;
FilmOptions s_options;

void setBackground(Renderer& r, const float rgb[3]) { r.setBackground3(rgb, rgb, rgb); }

// Zoom and pan that keep every pose inside the space the labels leave.
void Job::frameCamera(const std::vector<Renderer::PartMesh>& parts) {
    const Renderer::CameraXform cam = renderer.camera();  // right and up depend on the angles only
    const FilmLabels::Box box = labels.clear(caption);
    const float boxW = std::max(16.0f, box.x1 - box.x0), boxH = std::max(16.0f, box.y1 - box.y0);
    Vec3 target = film.viewCenter;
    float halfHeight = film.viewHalfHeight;
    if (!options.asInViewport) {
        float x0 = std::numeric_limits<float>::infinity(), x1 = -x0, y0 = x0, y1 = -x0;
        const auto point = [&](const Vec3& p) {
            const float x = dot(p, cam.right), y = dot(p, cam.up);
            x0 = std::min(x0, x); x1 = std::max(x1, x);
            y0 = std::min(y0, y); y1 = std::max(y1, y);
        };
        const float ends[] = {0.0f, 1.0f, film.clip.kind == Kind::Swing ? -1.0f : 0.0f, 0.0f, 0.0f};
        const float late[] = {0.0f, 0.0f, 0.0f, 1.0f, -1.0f};
        const auto include = [&](const std::vector<Renderer::PartMesh>& some) {
            for (const auto& part : some) {
                const auto& p = part.documentBody ? part.documentBody->pos : part.mesh.positions;
                const bool circles = part.dispLater.size() == p.size();
                const bool moves = part.disp.size() == p.size() && film.deformScale != 0.0f;
                for (size_t i = 0; i + 2 < p.size(); i += 3)
                    for (int e = 0; e < (!moves ? 1 : circles ? 5 : 3); ++e) {
                        const auto at = [&](size_t k) {
                            return p[k] + (moves ? film.deformScale * ends[e] * part.disp[k] : 0.0f) +
                                   (moves && circles ? film.deformScale * late[e] * part.dispLater[k] : 0.0f);
                        };
                        point({at(i), at(i + 1), at(i + 2)});
                    }
            }
        };
        include(parts);
        if (film.clip.kind == Kind::Motion)
            for (int i = 0; i < film.clip.states; ++i) include(film.parts(i));
        if (!(x1 >= x0)) x0 = y0 = -1.0f, x1 = y1 = 1.0f;
        const Vec3 center = renderer.modelCenter();
        target = center + cam.right * ((x0 + x1) * 0.5f - dot(center, cam.right)) +
                 cam.up * ((y0 + y1) * 0.5f - dot(center, cam.up));
        // World units per pixel that fit the larger side, with a little air.
        const float perPixel = 1.06f * std::max({(x1 - x0) / boxW, (y1 - y0) / boxH, 1e-9f});
        halfHeight = perPixel * options.height * 0.5f;
    }
    const float perPixel = 2.0f * halfHeight / options.height;
    target = target - cam.right * (((box.x0 + box.x1) * 0.5f - options.width * 0.5f) * perPixel) +
             cam.up * (((box.y0 + box.y1) * 0.5f - options.height * 0.5f) * perPixel);
    zoom = renderer.effectiveSceneRadius() * 1.05f / halfHeight;
    const Vec3 move = target - renderer.modelCenter();
    pan[0] = move.x; pan[1] = move.y; pan[2] = move.z;
}

bool Job::prepare(std::string& why) {
    int most = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &most);
    while (glGetError() != GL_NO_ERROR) {}
    if (std::max(options.width, options.height) * 3 > most) {
        why = "The graphics card cannot draw pictures this large. Choose a smaller size.";
        return false;
    }
    if (!renderer.init(options.width, options.height, why)) return false;
    if (glGetError() == GL_OUT_OF_MEMORY) {
        why = "The graphics card has too little free memory for this size. Choose a smaller size.";
        return false;
    }
    renderer.setBackdropEnabled(false);
    const bool still = options.format == FilmFormat::Png;
    frames = still ? 1 : frameCount(options.seconds, options.fps);

    const bool dark = options.background == FilmOptions::Dark;
    const float onPart[3] = {0.10f, 0.11f, 0.13f};
    const float onPaper[3] = {dark ? 0.75f : 0.15f, dark ? 0.78f : 0.17f, dark ? 0.82f : 0.20f};
    renderer.setEdgeStyle(onPart, onPaper, 1.4f * std::min(options.width, options.height) / 1080.0f);
    renderer.setGroundShadow(0, 0, 0, 0);
    const bool none[3] = {false, false, false};
    renderer.setPlanes(none, -1);
    renderer.setOrthographic(true);
    renderer.setMeshEdges(film.meshEdges);
    renderer.setRestOutline(film.restOutline);
    const float restTone[3] = {0.5f, 0.52f, 0.55f};
    if (options.background == FilmOptions::Transparent) renderer.setRestOutlineColor(restTone);
    if (film.cuts > 0) {
        const float cap[3] = {0.6f, 0.6f, 0.6f};
        renderer.setSectionPlanes(film.cutNormals, film.cutOffsets, film.cuts, cap, false);
    }

    caption = film.caption;
    caption.darkText = !dark;
    if (!options.title) caption.title.clear();
    if (!options.notes) caption.notes.clear();
    if (!film.always.empty()) caption.notes.insert(caption.notes.begin(), film.always);
    caption.legend.on = options.legend && film.colours;
    // Room for the changing line, so the part does not shift when its text does.
    if (film.live) caption.live = film.live(poseAt(film.clip, solvedPhase(film.clip)));

    renderer.renderOrbit(film.yaw, film.pitch, 1.0f);
    std::vector<Renderer::PartMesh> parts = film.parts(0);
    if (parts.empty()) { why = "The result could not be read. Run the study again."; return false; }
    std::vector<Renderer::PartMesh> shapes;  // setMeshes takes the arrays; the camera needs them too
    for (const auto& part : parts) {
        shapes.emplace_back();
        shapes.back().mesh.positions =
            part.documentBody ? part.documentBody->pos : part.mesh.positions;
        shapes.back().disp = part.disp;
        shapes.back().dispLater = part.dispLater;
    }
    renderer.setMeshes(std::move(parts));
    renderer.setFramingFrozen(true);
    renderer.setColormapMode(film.colours, caption.legend.display);
    renderer.setDeformScale(film.deformScale);
    frameCamera(shapes);
    return true;
}

std::vector<unsigned char> Job::picture(const float background[3]) {
    setBackground(renderer, background);
    renderer.renderOrbit(film.yaw, film.pitch, zoom, pan);
    return renderer.readRGBA();
}

std::vector<unsigned char> Job::draw(int frame) {
    const double phase = options.format == FilmFormat::Png ? film.stillPhase
                                                           : framePhase(film.clip, frame, frames);
    const Pose pose = poseAt(film.clip, phase);
    if (pose.state >= 0 && pose.state != state) {
        state = pose.state;
        if (film.clip.kind == Kind::Motion) renderer.setMeshes(film.parts(state));
        else renderer.setScalarValues(film.states->values[state]);
    }
    renderer.setResultPhase(pose.shape, valueGain(film.safetyFactor, pose.load), pose.late);

    std::vector<unsigned char> rgba;
    if (options.background == FilmOptions::Transparent) {
        // The same picture on black and on white tells how much of each pixel is covered.
        const float black[3] = {0, 0, 0}, white[3] = {1, 1, 1};
        rgba = picture(black);
        const std::vector<unsigned char> onWhite = picture(white);
        for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
            const int shows = (onWhite[i] - rgba[i] + onWhite[i + 1] - rgba[i + 1] + onWhite[i + 2] -
                               rgba[i + 2]) / 3;
            const int alpha = std::clamp(255 - shows, 0, 255);
            for (int c = 0; c < 3 && alpha > 0; ++c)
                rgba[i + c] = (unsigned char)std::min(255, rgba[i + c] * 255 / alpha);
            rgba[i + 3] = (unsigned char)alpha;
        }
    } else {
        const float light[3] = {1, 1, 1}, dark[3] = {0.075f, 0.085f, 0.10f};
        rgba = picture(options.background == FilmOptions::Dark ? dark : light);
        for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
    }
    if (film.live) caption.live = film.live(pose);
    labels.draw(rgba, caption);
    return rgba;
}

const char* extension(FilmFormat f) {
    return f == FilmFormat::Mp4 ? "mp4" : f == FilmFormat::Gif ? "gif" : f == FilmFormat::Png ? "png" : "";
}

bool needsEncoder(FilmFormat f) { return f == FilmFormat::Mp4 || f == FilmFormat::Gif; }

void askAndStart(AppState& st) {
    const FilmFormat f = s_options.format;
    const char* filter = f == FilmFormat::Mp4   ? "MP4 video (*.mp4)\0*.mp4\0"
                         : f == FilmFormat::Gif ? "GIF animation (*.gif)\0*.gif\0"
                         : f == FilmFormat::Png ? "PNG picture (*.png)\0*.png\0"
                                                : "Folder of PNG pictures\0*.*\0";
    std::string name = s_dialog->name;
    for (char& c : name)
        if (std::string("<>:\"/\\|?*").find(c) != std::string::npos || (unsigned char)c < 32) c = ' ';
    if (f != FilmFormat::PngFolder) name += std::string(".") + extension(f);
    std::string path = saveFileDialog(filter, extension(f), name.c_str());
    if (path.empty()) return;  // the dialog stays open
    if (f == FilmFormat::PngFolder) {
        // Always a new folder, so no picture of an earlier export is mixed in or replaced.
        const std::string wanted = path;
        std::error_code ec;
        for (int i = 2; fs::exists(fs::u8path(path), ec); ++i) path = wanted + " (" + std::to_string(i) + ")";
    }
    std::string why;
    if (startFilm(st, *s_dialog, s_options, path, why)) {
        s_dialog.reset();
        ImGui::CloseCurrentPopup();
    } else {
        st.toast(ToastLevel::Error, why);
    }
}

void drawDialog(AppState& st) {
    constexpr const char* kPopup = "Export animation###sim_film";
    if (s_openDialog) {
        ImGui::OpenPopup(kPopup);
        s_openDialog = false;
    }
    if (!s_dialog) return;
    ImGui::SetNextWindowSize(ImVec2(metrics::pmLabelCol() + metrics::reFieldW() + metrics::U(16.0f), 0.0f),
                             ImGuiCond_Always);
    if (!ImGui::BeginPopupModal(kPopup, nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings)) {
        s_dialog.reset();
        return;
    }
    FilmOptions& o = s_options;
    const bool moving = o.format != FilmFormat::Png;
    {
        kit::FieldGroup group("film", "Frames per second");
        static const char* const kFormats[] = {"MP4 video", "GIF animation", "PNG picture",
                                               "PNG pictures, one per frame"};
        int format = (int)o.format;
        if (kit::fieldEnum("format", "Format", &format, kFormats, 4,
                           kit::FieldOpts().withEnumStyle(kit::EnumStyle::Combo).withTip(
                               "MP4 for PowerPoint and most programs. GIF plays by itself on web pages "
                               "and in chats, with fewer colors.")))
            o.format = (FilmFormat)format;

        struct Size { const char* label; int w, h; };
        static const Size kSizes[] = {{"1920 \xc3\x97 1080 (Full HD)", 1920, 1080},
                                      {"2560 \xc3\x97 1440", 2560, 1440},
                                      {"3840 \xc3\x97 2160 (4K)", 3840, 2160},
                                      {"1440 \xc3\x97 1080 (4:3 slide)", 1440, 1080},
                                      {"1080 \xc3\x97 1080 (square)", 1080, 1080},
                                      {"Other", 0, 0}};
        static bool other = false;
        const char* labels[6];
        int size = 5;
        for (int i = 0; i < 6; ++i) {
            labels[i] = kSizes[i].label;
            if (!other && kSizes[i].w == o.width && kSizes[i].h == o.height) size = i;
        }
        if (kit::fieldEnum("size", "Size", &size, labels, 6)) {
            other = size == 5;
            if (!other) o.width = kSizes[size].w, o.height = kSizes[size].h;
        }
        if (size == 5) {
            const auto pixels = kit::FieldOpts().withUnit("px").withRange(320, 3840);
            kit::fieldInt("width", "Width", &o.width, pixels);
            kit::fieldInt("height", "Height", &o.height, pixels);
        }
        if (moving) {
            kit::fieldNumber("seconds", "Length", &o.seconds,
                             kit::FieldOpts().withUnit(kit::Unit::s).withRange(0.2, 120).withTip(
                                 "Time the animation takes to play once."));
            // A GIF counts in hundredths of a second, so only these rates play evenly.
            static const int kVideo[] = {24, 25, 30, 60}, kGif[] = {10, 20, 25, 50};
            const int* rates = o.format == FilmFormat::Gif ? kGif : kVideo;
            std::string names[4];
            const char* items[4];
            int rate = -1;
            for (int i = 0; i < 4; ++i) {
                names[i] = std::to_string(rates[i]);
                items[i] = names[i].c_str();
                if (rates[i] == o.fps) rate = i;
            }
            if (rate < 0) o.fps = rates[rate = 2];
            if (kit::fieldEnum("fps", "Frames per second", &rate, items, 4)) o.fps = rates[rate];
        }
        const bool noAlpha = o.format == FilmFormat::Mp4;
        if (noAlpha && o.background == FilmOptions::Transparent) o.background = FilmOptions::Light;
        static const char* const kBackgrounds[] = {"Light", "Dark", "Transparent"};
        static const char* const kReasons[] = {nullptr, nullptr, "MP4 video has no transparency."};
        const bool disabled[3] = {false, false, noAlpha};
        int background = o.background;
        auto opts = kit::FieldOpts().withTip("Transparent keeps dark text, for a light slide.");
        if (noAlpha) opts.withItemDisabled(disabled, kReasons);
        if (kit::fieldEnum("background", "Background", &background, kBackgrounds, 3, opts))
            o.background = (FilmOptions::Background)background;
        static const char* const kFraming[] = {"Whole part", "As in the viewport"};
        int framing = o.asInViewport ? 1 : 0;
        if (kit::fieldEnum("framing", "Shows", &framing, kFraming, 2,
                           kit::FieldOpts().withTip("Both look from the viewport's direction. Whole part "
                                                    "keeps every position of the part in the picture.")))
            o.asInViewport = framing == 1;
        kit::fieldCheckbox("title", "Title", &o.title);
        if (s_dialog->colours) kit::fieldCheckbox("legend", "Color legend", &o.legend);
        kit::fieldCheckbox("notes", "Scale and notes", &o.notes,
                           kit::FieldOpts().withTip("How much larger than real the deformation is drawn, "
                                                    "and what the animation shows."));
    }
    if (!s_dialog->always.empty()) kit::dimText(("Every picture also says: " + s_dialog->always).c_str());

    static std::string encoder;
    static double checked = -1e9;
    if (encoder.empty() && ImGui::GetTime() - checked > 2.0) {
        encoder = filmEncoder();
        checked = ImGui::GetTime();
    }
    std::string blocked;
    if ((long long)o.width * o.height > kMostPixels) blocked = "Too large. 3840 \xc3\x97 2160 is the most.";
    else if (needsEncoder(o.format) && encoder.empty())
        blocked = chudware::platform::toolNotReady("The video encoder", "Install FFmpeg to export videos.");
    else if (filmRunning()) blocked = "Another animation is being exported.";
    if (!blocked.empty()) kit::inlineStatus(blocked.c_str(), kit::Tone::Warn);

    kit::gapRow();
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const ImVec2 half((ImGui::GetContentRegionAvail().x - gap) * 0.5f, metrics::reBtnH());
    if (kit::secondaryButton("Cancel###film_cancel", true, nullptr, half) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        s_dialog.reset();
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (kit::primaryButton("Export...###film_export", blocked.empty(), blocked.c_str(), half) && s_dialog)
        askAndStart(st);
    ImGui::EndPopup();
}

void drawProgress() {
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(view->WorkPos.x + view->WorkSize.x * 0.5f,
                                   view->WorkPos.y + view->WorkSize.y - metrics::px(56)),
                            ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(metrics::px(360), 0.0f));
    if (ImGui::Begin("##film_progress", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_AlwaysAutoResize)) {
        const int done = s_job->writer->written();
        const std::string text = done < s_job->frames
            ? "Exporting animation: " + std::to_string(done) + " of " + std::to_string(s_job->frames)
            : std::string("Finishing the file\xe2\x80\xa6");
        ImGui::TextUnformatted(text.c_str());
        kit::progressBar(done < s_job->frames ? done / float(s_job->frames) : -1.0f);
        if (kit::secondaryButton("Cancel export")) s_job->writer->cancel();
    }
    ImGui::End();
}

}  // namespace

void openFilmDialog(Film film) {
    s_options.seconds = film.seconds;
    s_dialog = std::make_unique<Film>(std::move(film));
    s_openDialog = true;
}

bool startFilm(AppState& st, const Film& film, const FilmOptions& options, const std::string& path,
               std::string& why) {
    if (s_job) { why = "Another animation is being exported."; return false; }
    FilmOptions o = options;
    if (o.format == FilmFormat::Mp4) o.width &= ~1, o.height &= ~1;  // its colours cover 2 x 2 pixels
    auto job = std::make_unique<Job>(film, o, st.assets);
    if (!job->prepare(why)) return false;
    FilmSpec spec;
    spec.format = o.format;
    spec.path = path;
    spec.width = o.width;
    spec.height = o.height;
    spec.fps = o.fps;
    spec.frames = job->frames;
    job->writer = std::make_unique<FilmWriter>(spec);
    s_job = std::move(job);
    return true;
}

bool filmRunning() { return s_job != nullptr; }
void cancelFilm() { if (s_job) s_job->writer->cancel(); }

void tickFilm(AppState& st) {
    drawDialog(st);
    if (!s_job) return;
    anim::requestFrames();
    // A few pictures per UI frame at most, so the window keeps answering.
    const auto start = std::chrono::steady_clock::now();
    while (s_job->drawn < s_job->frames && s_job->writer->wantsFrame() &&
           std::chrono::steady_clock::now() - start < std::chrono::milliseconds(12))
        s_job->writer->add(s_job->draw(s_job->drawn++));
    drawProgress();
    const FilmWriter::State state = s_job->writer->state();
    if (state == FilmWriter::State::Working) return;
    if (state == FilmWriter::State::Done) {
        const std::string path = s_job->writer->path();
        toastWithAction(st, ToastLevel::Success, "Saved " + fs::u8path(path).filename().u8string(),
                        "Show in folder", [path](AppState&) { revealInFileManager(path); });
    } else if (state == FilmWriter::State::Failed) {
        st.toast(ToastLevel::Error, "The animation was not exported. " + s_job->writer->error());
    } else {
        st.toast(ToastLevel::Info, "Export cancelled. No file was left behind.");
    }
    s_job.reset();
}

void shutdownFilm() {
    s_job.reset();
    s_dialog.reset();
}

}  // namespace ui::simanim
