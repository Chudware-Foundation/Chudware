#include "film_writer.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "../../platform/pipe_process.h"
#include "stb_image_write.h"

namespace ui {

namespace fs = std::filesystem;
using chudware::platform::PipeProcess;

namespace {

std::string readText(const std::string& path) {
    std::ifstream in(fs::u8path(path), std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void removeAll(const std::string& path) {
    std::error_code ec;
    fs::remove_all(fs::u8path(path), ec);
}

bool writePng(const std::string& path, int w, int h, const std::vector<unsigned char>& rgba) {
    std::ofstream out(fs::u8path(path), std::ios::binary);
    const auto put = [](void* to, void* data, int size) {
        static_cast<std::ofstream*>(to)->write(static_cast<const char*>(data), size);
    };
    return stbi_write_png_to_func(put, &out, w, h, 4, rgba.data(), w * 4) && out.flush().good();
}

}  // namespace

std::string filmEncoder() { return chudware::platform::programOnPath("ffmpeg"); }

FilmWriter::FilmWriter(FilmSpec spec) : spec_(std::move(spec)) {
    thread_ = std::thread([this] { run(); });
}

FilmWriter::~FilmWriter() {
    cancel();
    thread_.join();
}

bool FilmWriter::wantsFrame() const {
    std::lock_guard<std::mutex> hold(lock_);
    return state_ == State::Working && !cancelled_ && added_ < spec_.frames && waiting_.size() < 3;
}

void FilmWriter::add(std::vector<unsigned char> rgba) {
    std::lock_guard<std::mutex> hold(lock_);
    waiting_.push_back(std::move(rgba));
    ++added_;
    wake_.notify_all();
}

void FilmWriter::cancel() {
    std::lock_guard<std::mutex> hold(lock_);
    cancelled_ = true;
    if (process_) process_->kill();
    wake_.notify_all();
}

bool FilmWriter::fail(const std::string& why) {
    if (error_.empty()) error_ = why;
    return false;
}

bool FilmWriter::next(std::vector<unsigned char>& rgba) {
    std::unique_lock<std::mutex> hold(lock_);
    wake_.wait(hold, [&] { return cancelled_ || !waiting_.empty(); });
    if (cancelled_) return false;
    rgba = std::move(waiting_.front());
    waiting_.pop_front();
    if (rgba.size() == size_t(spec_.width) * spec_.height * 4) return true;
    return fail("A picture has the wrong size.");
}

void FilmWriter::run() {
    const std::string partial = spec_.path + ".partial";
    log_ = spec_.path + ".partial.log";
    const bool pictures = spec_.format == FilmFormat::Png || spec_.format == FilmFormat::PngFolder;
    removeAll(partial);
    bool ok = pictures ? writePngs(partial) : writeVideo(partial);
    if (ok) {
        // From here on a cancel is too late: the file is there or the rename failed.
        std::lock_guard<std::mutex> hold(lock_);
        std::error_code ec;
        if (cancelled_) ok = false;
        else if (fs::rename(fs::u8path(partial), fs::u8path(spec_.path), ec); ec)
            ok = fail("The file could not be put in place: " + ec.message() +
                      " Is it open in another program?");
    }
    if (!ok) removeAll(partial);
    removeAll(log_);
    state_ = ok ? State::Done : cancelled_ ? State::Cancelled : State::Failed;
}

bool FilmWriter::writePngs(const std::string& partial) {
    const bool folder = spec_.format == FilmFormat::PngFolder;
    std::error_code ec;
    if (folder && !fs::create_directory(fs::u8path(partial), ec))
        return fail("The folder could not be made: " + ec.message());
    std::vector<unsigned char> rgba;
    for (int i = 0; i < spec_.frames; ++i) {
        if (!next(rgba)) return false;
        char name[32];
        std::snprintf(name, sizeof name, "/frame_%04d.png", i + 1);
        if (!writePng(folder ? partial + name : partial, spec_.width, spec_.height, rgba))
            return fail("The picture could not be written. Is the disk full?");
        ++written_;
    }
    return true;
}

// Run the encoder once, feeding it the pictures when `withFrames`.
bool FilmWriter::encode(const std::vector<std::string>& arguments, bool withFrames) {
    std::vector<std::string> argv = {encoder_, "-hide_banner", "-loglevel", "error", "-y"};
    argv.insert(argv.end(), arguments.begin(), arguments.end());
    const auto process = std::make_shared<PipeProcess>();
    std::string why;
    {
        std::lock_guard<std::mutex> hold(lock_);
        if (cancelled_) return false;
        if (!process->start(argv, log_, why)) return fail("The video encoder did not start: " + why);
        process_ = process;
    }
    bool fed = true;
    std::vector<unsigned char> rgba;
    for (int i = 0; withFrames && fed && i < spec_.frames; ++i) {
        fed = next(rgba) && process->write(rgba.data(), rgba.size());
        if (fed) ++written_;
    }
    if (!fed && (cancelled_ || !error_.empty())) process->kill();
    const int code = process->finish();
    {
        std::lock_guard<std::mutex> hold(lock_);
        process_.reset();
    }
    if (cancelled_) return false;
    if (fed && code == 0) return true;
    std::string said = readText(log_);
    if (said.size() > 400) said = said.substr(said.size() - 400);
    return fail("The video encoder stopped. " + said);
}

bool FilmWriter::writeVideo(const std::string& partial) {
    encoder_ = filmEncoder();
    if (encoder_.empty()) return fail("The video encoder is not ready yet.");
    const std::vector<std::string> frames = {
        "-f", "rawvideo", "-pix_fmt", "rgba", "-s",
        std::to_string(spec_.width) + "x" + std::to_string(spec_.height), "-r",
        std::to_string(spec_.fps), "-i", "-"};
    if (spec_.format == FilmFormat::Mp4) {
        // H.264 with 4:2:0 colour, the only kind PowerPoint plays everywhere. The copy Chudware
        // installs has OpenH264; another copy on PATH may have x264.
        if (!encode({"-encoders"}, false)) return false;
        const std::string has = readText(log_);
        const char* codec = nullptr;
        for (const char* name : {"libx264", "libopenh264", "h264_mf"})
            if (!codec && has.find(std::string(" ") + name + " ") != std::string::npos) codec = name;
        if (!codec) return fail("This video encoder cannot write H.264.");
        std::vector<std::string> args = frames;
        for (const char* a : {"-an", "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=yuv420p",
                              "-c:v", codec})
            args.push_back(a);
        if (std::string(codec) == "libx264") {
            for (const char* a : {"-crf", "16", "-preset", "medium"}) args.push_back(a);
        } else {
            const long long rate =
                std::clamp<long long>(spec_.width * 1LL * spec_.height * spec_.fps / 5, 8000000, 80000000);
            args.push_back("-b:v");
            args.push_back(std::to_string(rate));
        }
        for (const char* a : {"-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709",
                              "-color_range", "tv", "-movflags", "+faststart", "-f", "mp4"})
            args.push_back(a);
        args.push_back(partial);
        return encode(args, true);
    }
    // GIF holds 256 colours. Keep the pictures without loss first, then choose the colours from all
    // of them, so the legend and the part keep the same ones through the whole film.
    const std::string whole = partial + ".mkv", palette = partial + ".palette.png";
    std::vector<std::string> args = frames;
    for (const char* a : {"-c:v", "ffv1", "-pix_fmt", "bgra", "-f", "matroska"}) args.push_back(a);
    args.push_back(whole);
    const bool ok =
        encode(args, true) &&
        encode({"-i", whole, "-vf", "palettegen=reserve_transparent=1:stats_mode=full", "-frames:v",
                "1", "-update", "1", palette}, false) &&
        encode({"-i", whole, "-i", palette, "-lavfi",
                "paletteuse=dither=sierra2_4a:alpha_threshold=128:diff_mode=rectangle", "-loop", "0",
                "-f", "gif", partial}, false);
    removeAll(whole);
    removeAll(palette);
    return ok;
}

}  // namespace ui
