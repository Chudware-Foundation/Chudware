// Animated results: the frames against the solved field, and the files an export writes.
#include "platform/pipe_process.h"
#include "render/result_shape.h"
#include "result_ramp.h"
#include "ui/sim/film_writer.h"
#include "ui/sim/sim_animation_model.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;
using namespace ui;
using namespace ui::simanim;

#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "Line %d failed: %s\n", __LINE__, #test); return 1; } } while (0)

static bool near(double a, double b, double tol = 1e-6) { return std::fabs(a - b) <= tol; }

static int frames() {
    // A solved cantilever strip: tip displacement 0.4 mm, stress 120 MPa at the root.
    const std::vector<float> base{0,0,0, 100,0,0, 0,10,0}, disp{0,0,0, 0,0,-0.4f, 0,0,0};
    const std::vector<float> stress{120.0f, 0.0f, 60.0f};
    const std::vector<uint32_t> triangle{0, 1, 2};
    const float drawn = 50.0f;  // times larger than it is

    Clip once;
    once.kind = Kind::Load;
    once.back = false;
    CHECK(near(poseAt(once, 0.0).load, 0.0) && near(poseAt(once, 1.0).load, 1.0));
    CHECK(near(poseAt(once, 0.5).load, 0.5));
    for (double phase : {0.0, 0.2, 0.5, 0.8, 1.0}) {
        const Pose pose = poseAt(once, phase);
        const float s = pose.load;
        CHECK(pose.shape == s);  // displacement and stress in step
        // The tip where the solver puts it for that part of the load.
        const auto shape = render::deformedShape(base, disp, triangle, drawn * pose.shape);
        CHECK(near(shape.pos[5], s * -0.4 * drawn, 1e-4));
        // The colour of that part of the stress, on the scale of the full result.
        float shown[3], expected[3];
        result_ramp::color({}, stress[2] * valueGain(false, s), 0, 120, shown);
        result_ramp::color({}, 60.0f * s, 0, 120, expected);
        CHECK(std::memcmp(shown, expected, sizeof shown) == 0);
        // Safety factor 200 / stress: half the load, twice the factor.
        if (s > 0.01f) CHECK(near((200.0 / 120.0) * valueGain(true, s), 200.0 / (120.0 * s), 1e-3));
    }
    CHECK(std::isfinite(valueGain(true, 0.0f)));

    Clip back = once;
    back.back = true;
    CHECK(near(poseAt(back, 0.5).load, 1.0) && near(poseAt(back, 1.0).load, 0.0, 1e-6));
    CHECK(near(poseAt(back, solvedPhase(back)).load, 1.0) && near(poseAt(once, solvedPhase(once)).load, 1.0));

    Clip swing;
    swing.kind = Kind::Swing;
    CHECK(near(poseAt(swing, 0.25).shape, 1.0) && near(poseAt(swing, 0.75).shape, -1.0));
    CHECK(near(poseAt(swing, 0.75).load, 1.0));  // the far side is as strongly coloured
    CHECK(near(poseAt(swing, 0.5).shape, 0.0) && poseAt(swing, 0.5).late == 0.0f);
    // A part that turns: the tip runs in a circle, always at full colour, from the later movement to the solved one.
    swing.circles = true;
    const std::vector<float> later{0,0,0, 0,0.4f,0, 0,0,0};
    for (double phase : {0.0, 0.1, 0.25, 0.5, 0.8}) {
        const Pose pose = poseAt(swing, phase);
        const auto moved = render::posedMovement(disp, later, pose.shape, pose.late);
        CHECK(near(std::hypot(moved[4], moved[5]), 0.4) && near(pose.load, 1.0));
        CHECK(near(moved[4], -0.4 * std::cos(6.283185307179586 * phase)));
        CHECK(near(moved[5], -0.4 * std::sin(6.283185307179586 * phase)));
    }

    // Films that repeat do not show the same frame twice at the seam; others end on the result.
    CHECK(frameCount(4.0, 30) == 120);
    CHECK(near(framePhase(back, 119, 120), 119.0 / 120.0));
    CHECK(near(framePhase(once, 119, 120), 1.0));

    // Heat: the last state that has been reached, never a blend.
    Clip heat;
    heat.kind = Kind::Time;
    heat.times = {0.0, 1.0, 3.0, 10.0};
    heat.states = 4;
    CHECK(poseAt(heat, 0.0).state == 0 && poseAt(heat, 0.099).state == 0);
    CHECK(poseAt(heat, 0.1).state == 1 && poseAt(heat, 0.29).state == 1);
    CHECK(poseAt(heat, 0.3).state == 2 && poseAt(heat, 0.999).state == 2 && poseAt(heat, 1.0).state == 3);
    CHECK(near(poseAt(heat, 0.35).time, 3.5));
    CHECK(near(stateTime("temperature@2.5"), 2.5) && stateTime("temperature") < 0);

    Clip motion;
    motion.kind = Kind::Motion;
    motion.states = 24;
    int seen[24] = {};
    for (int i = 0; i < 48; ++i) ++seen[poseAt(motion, framePhase(motion, i, 48)).state];
    for (int count : seen) CHECK(count == 2);
    return 0;
}

static std::vector<unsigned char> picture(int w, int h, int frame, bool holes) {
    std::vector<unsigned char> rgba(size_t(w) * h * 4, 255);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            unsigned char* p = &rgba[(size_t(y) * w + x) * 4];
            const bool bar = x >= frame * 8 && x < frame * 8 + 40;
            p[0] = bar ? 200 : 20; p[1] = 40; p[2] = bar ? 20 : 180;
            p[3] = holes && !bar ? 0 : 255;
        }
    return rgba;
}

static FilmWriter::State write(const FilmSpec& spec, bool holes, std::string& error) {
    FilmWriter writer(spec);
    for (int added = 0; writer.state() == FilmWriter::State::Working;) {
        if (writer.wantsFrame()) writer.add(picture(spec.width, spec.height, added++, holes));
        else std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    error = writer.error();
    return writer.state();
}

static std::string output(std::vector<std::string> argv, const fs::path& log) {
    chudware::platform::PipeProcess process;
    std::string error;
    if (!process.start(argv, log.u8string(), error)) return error;
    process.finish();
    std::ifstream in(log);
    return {std::istreambuf_iterator<char>(in), {}};
}

static int files() {
    const fs::path dir = fs::temp_directory_path() / fs::u8path("chudware film t\xc3\xa9st");
    fs::remove_all(dir);
    fs::create_directories(dir);
    const auto count = [&] { return std::distance(fs::directory_iterator(dir), fs::directory_iterator()); };
    std::string error;

    FilmSpec pictures{FilmFormat::PngFolder, (dir / "frames").u8string(), 320, 180, 30, 5};
    CHECK(write(pictures, true, error) == FilmWriter::State::Done);
    CHECK(count() == 1);
    CHECK(std::distance(fs::directory_iterator(dir / "frames"), fs::directory_iterator()) == 5);
    CHECK(fs::file_size(dir / "frames" / "frame_0005.png") > 100);

    // A cancelled export leaves nothing, whatever it had written.
    for (FilmFormat format : {FilmFormat::Mp4, FilmFormat::Gif, FilmFormat::PngFolder}) {
        if (format != FilmFormat::PngFolder && filmEncoder().empty()) continue;
        FilmWriter writer({format, (dir / "cancelled").u8string(), 320, 180, 30, 100});
        for (int added = 0; added < 20;)
            if (writer.wantsFrame()) writer.add(picture(320, 180, added++, false));
        writer.cancel();
        while (writer.state() == FilmWriter::State::Working)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        CHECK(writer.state() == FilmWriter::State::Cancelled);
        CHECK(count() == 1);
    }
    // Nor does one that cannot be written.
    FilmSpec nowhere{FilmFormat::Mp4, (dir / "missing" / "film.mp4").u8string(), 320, 180, 30, 3};
    CHECK(write(nowhere, false, error) == FilmWriter::State::Failed && !error.empty());
    CHECK(count() == 1);

    if (filmEncoder().empty()) {
        std::printf("No video encoder on PATH: MP4 and GIF were not tested.\n");
        fs::remove_all(dir);
        return 0;
    }
    FilmSpec video{FilmFormat::Mp4, (dir / "film.mp4").u8string(), 320, 180, 30, 45};
    const auto videoState = write(video, false, error);
    if (videoState != FilmWriter::State::Done) std::fprintf(stderr, "%s\n", error.c_str());
    CHECK(videoState == FilmWriter::State::Done);
    FilmSpec gif{FilmFormat::Gif, (dir / "film.gif").u8string(), 320, 180, 25, 25};
    const auto gifState = write(gif, true, error);
    if (gifState != FilmWriter::State::Done) std::fprintf(stderr, "%s\n", error.c_str());
    CHECK(gifState == FilmWriter::State::Done);
    CHECK(count() == 3);

    const std::string probe = chudware::platform::programOnPath("ffprobe");
    if (!probe.empty()) {
        const auto ask = [&](const char* file) {
            return output({probe, "-v", "error", "-count_frames", "-show_entries",
                           "stream=codec_name,pix_fmt,width,height,nb_read_frames,r_frame_rate:format=duration",
                           "-of", "default=nw=1", (dir / file).u8string()}, dir / "log");
        };
        const auto has = [](const std::string& text, const char* what) {
            const bool found = text.find(what) != std::string::npos;
            if (!found) std::fprintf(stderr, "no %s in\n%s", what, text.c_str());
            return found;
        };
        const std::string mp4 = ask("film.mp4"), g = ask("film.gif");
        CHECK(has(mp4, "codec_name=h264") && has(mp4, "pix_fmt=yuv420p") && has(mp4, "width=320") &&
              has(mp4, "height=180") && has(mp4, "nb_read_frames=45") && has(mp4, "duration=1.500"));
        CHECK(has(g, "codec_name=gif") && has(g, "width=320") && has(g, "nb_read_frames=25") &&
              has(g, "duration=1.0"));
    }
    // The colours and the empty places come back.
    const std::string raw = (dir / "raw").u8string();
    output({filmEncoder(), "-v", "error", "-y", "-i", (dir / "film.mp4").u8string(), "-vf",
            "select=eq(n\\,10)", "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "rgb24", raw}, dir / "log");
    std::ifstream in(raw, std::ios::binary);
    std::vector<char> rgb((std::istreambuf_iterator<char>(in)), {});
    CHECK(rgb.size() == 320 * 180 * 3);
    const auto at = [&](int x, int c) { return (int)(unsigned char)rgb[(90 * 320 + x) * 3 + c]; };
    CHECK(std::abs(at(100, 0) - 200) < 12 && std::abs(at(100, 2) - 20) < 12);  // the bar of frame 10
    CHECK(std::abs(at(200, 0) - 20) < 12 && std::abs(at(200, 2) - 180) < 12);
    in.close();
    output({filmEncoder(), "-v", "error", "-y", "-i", (dir / "film.gif").u8string(), "-frames:v", "1",
            "-f", "rawvideo", "-pix_fmt", "rgba", raw}, dir / "log");
    std::ifstream again(raw, std::ios::binary);
    std::vector<char> rgba((std::istreambuf_iterator<char>(again)), {});
    CHECK(rgba.size() == 320 * 180 * 4);
    CHECK((unsigned char)rgba[(90 * 320 + 20) * 4 + 3] == 255 && rgba[(90 * 320 + 200) * 4 + 3] == 0);
    again.close();
    fs::remove_all(dir);
    return 0;
}

int main() {
    if (frames() || files()) return 1;
    std::printf("Animation frames and files are right.\n");
    return 0;
}
