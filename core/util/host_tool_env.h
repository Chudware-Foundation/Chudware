// Environment for launching programs that are not part of Chudware (file dialogs, browser,
// KiCad, firmware tools) on Linux/macOS. POSIX only. services/outside_env.py is the Python side.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif

namespace chudware::util {

// The packaged launcher puts our bundled libraries first on LD_LIBRARY_PATH. The host's
// own programs must not load them: kdialog, zenity or a browser built against other
// versions can die before showing a window. This is environ without that entry.
class HostToolEnv {
public:
    HostToolEnv() {
#ifdef __APPLE__
        char** const inherited = *_NSGetEnviron();
#else
        char** const inherited = environ;
#endif
        for (char** entry = inherited; entry && *entry; ++entry) {
            std::string value(*entry);
            if (keep(value)) entries_.push_back(std::move(value));
        }
        for (auto& entry : entries_) pointers_.push_back(entry.data());
        pointers_.push_back(nullptr);
    }
    HostToolEnv(const HostToolEnv&) = delete;
    HostToolEnv& operator=(const HostToolEnv&) = delete;
    char* const* data() const { return pointers_.data(); }

private:
    // False when the variable would be left empty.
    static bool keep(std::string& entry) {
#ifdef __linux__
        static const std::string key = "LD_LIBRARY_PATH=";
        if (entry.compare(0, key.size(), key) != 0) return true;
        std::error_code ec;
        const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
        if (ec) return true;
        const std::string ours = (exe.parent_path().parent_path() / "lib").string();
        // Run from source inside the system's Python: that is not our folder.
        if (ours == "/usr/lib" || ours == "/usr/local/lib") return true;
        std::string kept;
        for (size_t start = key.size(); start <= entry.size();) {
            size_t end = entry.find(':', start);
            if (end == std::string::npos) end = entry.size();
            const std::string dir = entry.substr(start, end - start);
            if (!dir.empty() && dir != ours && dir.compare(0, ours.size() + 1, ours + "/") != 0)
                kept += (kept.empty() ? "" : ":") + dir;
            start = end + 1;
        }
        entry = key + kept;
        return !kept.empty();
#else
        (void)entry;
        return true;
#endif
    }

    std::vector<std::string> entries_;
    std::vector<char*> pointers_;
};

}  // namespace chudware::util
