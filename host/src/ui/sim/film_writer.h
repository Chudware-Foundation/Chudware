// Writes finished pictures to an MP4, a GIF, one PNG or a folder of PNGs, on its own thread.
// The result appears under its name only when it is complete; until then, and after a cancel or
// an error, nothing is there. No GL and no ImGui (tests/test_sim_animation.cpp).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace chudware::platform { class PipeProcess; }

namespace ui {

enum class FilmFormat { Mp4, Gif, Png, PngFolder };

struct FilmSpec {
    FilmFormat format = FilmFormat::Mp4;
    std::string path;             // the file; for PngFolder the folder to make
    int width = 1920, height = 1080;  // even for MP4
    int fps = 30;                 // at most 50 for GIF
    int frames = 1;
};

// The encoder program, or "" while Chudware is still setting it up. Only MP4 and GIF need it.
std::string filmEncoder();

class FilmWriter {
public:
    enum class State { Working, Done, Failed, Cancelled };

    explicit FilmWriter(FilmSpec spec);
    ~FilmWriter();  // cancels when it is still working

    bool wantsFrame() const;                    // false while enough of them wait
    void add(std::vector<unsigned char> rgba);  // width * height * 4, top row first
    void cancel();

    State state() const { return state_; }
    int written() const { return written_; }
    // Valid once state() is no longer Working.
    const std::string& error() const { return error_; }
    const std::string& path() const { return spec_.path; }

private:
    void run();
    bool next(std::vector<unsigned char>& rgba);
    bool writePngs(const std::string& partial);
    bool writeVideo(const std::string& partial);
    bool encode(const std::vector<std::string>& arguments, bool withFrames);
    bool fail(const std::string& why);

    FilmSpec spec_;
    std::string log_, encoder_;
    mutable std::mutex lock_;
    std::condition_variable wake_;
    std::deque<std::vector<unsigned char>> waiting_;
    int added_ = 0;
    std::shared_ptr<chudware::platform::PipeProcess> process_;
    std::atomic<bool> cancelled_{false};
    std::atomic<int> written_{0};
    std::atomic<State> state_{State::Working};
    std::string error_;
    std::thread thread_;
};

}  // namespace ui
