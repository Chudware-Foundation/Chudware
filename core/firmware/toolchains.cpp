#include "firmware/toolchains.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <sstream>

#include "firmware/rp2.h"
#include "firmware/subprocess.h"

namespace chudware::firmware {
namespace {

namespace fs = std::filesystem;

constexpr size_t kStderrCap = 64000;  // contract §3 bound

std::string cap(const std::string& text) {
    if (text.size() <= kStderrCap) return text;
    return text.substr(0, kStderrCap) + "\n\xE2\x80\xA6[truncated]";  // "…"
}

std::vector<std::string> parse_warnings(const std::string& text) {
    std::vector<std::string> out;
    std::string line;
    std::istringstream in(text);
    while (std::getline(in, line)) {
        std::string stripped = line;
        size_t b = stripped.find_first_not_of(" \t\r");
        stripped = b == std::string::npos ? "" : stripped.substr(b);
        size_t e = stripped.find_last_not_of(" \t\r");
        if (e != std::string::npos) stripped = stripped.substr(0, e + 1);
        if (line.find(": warning:") != std::string::npos ||
            stripped.rfind("warning:", 0) == 0) {
            out.push_back(stripped);
        }
    }
    return out;
}

// First file under `base` matching any of the suffixes, sorted order (mirrors
// toolchains._first_glob — sorted rglob hits, first match wins).
std::optional<std::string> first_glob(const fs::path& base,
                                      std::initializer_list<const char*> exts) {
    std::error_code ec;
    for (const char* ext : exts) {
        std::vector<fs::path> hits;
        if (fs::is_directory(base, ec)) {
            for (auto it = fs::recursive_directory_iterator(base, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (it->is_regular_file(ec) && it->path().extension() == ext)
                    hits.push_back(it->path());
            }
        }
        std::sort(hits.begin(), hits.end());
        if (!hits.empty()) return hits.front().string();
    }
    return std::nullopt;
}

BuildResult not_found(const std::string& tool, const std::vector<std::string>& cmd,
                      std::chrono::steady_clock::time_point t0) {
    BuildResult r;
    r.success = false;
    r.returncode = -1;
    r.cmd = cmd;
    r.stderr_text = "toolchain_not_found: '" + tool + "' is not installed / not on PATH";
    r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return r;
}

double elapsed_ms(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

BuildResult run_build(const std::vector<std::string>& cmd, const fs::path& cwd,
                      double timeout_s, std::chrono::steady_clock::time_point t0,
                      const std::string& combined_prefix = "") {
    RunResult rr = run_capture(cmd, cwd.string(), timeout_s);
    std::string combined = combined_prefix + rr.stdout_text + rr.stderr_text;
    BuildResult r;
    if (rr.not_found) {
        r.success = false;
        r.returncode = -1;
        r.stderr_text = "toolchain_not_found: executable '" + cmd[0] + "' not on PATH";
    } else if (rr.timed_out) {
        r.success = false;
        r.returncode = -1;
        r.stderr_text = "timeout: '" + cmd[0] + "' exceeded " +
                        std::to_string(static_cast<long long>(timeout_s)) + "s";
    } else {
        r.returncode = rr.returncode;
        r.stderr_text = cap(combined);
    }
    r.cmd = cmd;
    r.warnings = parse_warnings(combined);
    r.ms = elapsed_ms(t0);
    return r;
}

// `cmake <configure>` then `cmake --build <build_dir>`; artifacts are the caller's to find.
// A failed configure comes back with cmd == configure.
BuildResult configure_and_build(const std::vector<std::string>& configure, const fs::path& root,
                                const fs::path& build_dir, double timeout_s,
                                std::chrono::steady_clock::time_point t0) {
    RunResult conf = run_capture(configure, root.string(), timeout_s);
    std::string combined = conf.stdout_text + conf.stderr_text;
    if (conf.not_found || conf.timed_out || conf.returncode != 0) {
        BuildResult r;
        r.success = false;
        r.returncode = conf.returncode;
        r.cmd = configure;
        r.stderr_text = cap(combined);
        r.warnings = parse_warnings(combined);
        r.ms = elapsed_ms(t0);
        return r;
    }
    std::vector<std::string> build = {"cmake", "--build", build_dir.string()};
    return run_build(build, root, timeout_s, t0, combined);
}

BuildResult build_cmake(const Project& project, double timeout_s) {
    auto t0 = std::chrono::steady_clock::now();
    fs::path root = project.root_dir();
    fs::path build_dir = project.build_path();
    if (which("cmake").empty()) return not_found("cmake", {"cmake"}, t0);
    if (which("arm-none-eabi-gcc").empty())
        return not_found("arm-none-eabi-gcc", {"arm-none-eabi-gcc"}, t0);

    std::string generator = which("ninja").empty() ? "Unix Makefiles" : "Ninja";
    fs::path tc_file = root / "cmake" / "arm-none-eabi-toolchain.cmake";
    std::vector<std::string> configure = {
        "cmake", "-S", root.string(), "-B", build_dir.string(),
        "-G", generator, "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
    };
    std::error_code ec;
    if (fs::is_regular_file(tc_file, ec))
        configure.push_back("-DCMAKE_TOOLCHAIN_FILE=" + tc_file.string());

    BuildResult r = configure_and_build(configure, root, build_dir, timeout_s, t0);
    if (r.cmd == configure) return r;  // the configure step failed
    r.elf_path = first_glob(build_dir, {".elf", ".bin", ".hex"});
    r.map_path = first_glob(build_dir, {".map"});
    r.success = (r.returncode == 0 && r.elf_path.has_value());
    return r;
}

// RP2040 / RP2350 with the Raspberry Pi Pico SDK (contract §14). The SDK brings its own
// arm-none-eabi toolchain file; picotool turns the ELF into the UF2.
BuildResult build_pico(const Project& project, double timeout_s) {
    auto t0 = std::chrono::steady_clock::now();
    fs::path root = project.root_dir();
    fs::path build_dir = project.build_path();
    if (!rp2_board(project.mcu_family)) {
        BuildResult r = not_found("pico-sdk", {"cmake"}, t0);
        r.stderr_text = "invalid_project: mcu_family '" + project.mcu_family +
                        "' is not an RP2 board (pico, pico_w, pico2, pico2_w, rp2350b, rp2040, rp2350)";
        return r;
    }
    if (which("cmake").empty()) return not_found("cmake", {"cmake"}, t0);
    if (which("arm-none-eabi-gcc").empty())
        return not_found("arm-none-eabi-gcc", {"arm-none-eabi-gcc"}, t0);
    if (which("arm-none-eabi-g++").empty())  // the SDK's toolchain file needs it
        return not_found("arm-none-eabi-g++", {"arm-none-eabi-g++"}, t0);
    const PicoSdk sdk = locate_pico_sdk();
    if (sdk.sdk.empty()) {
        BuildResult r = not_found("pico-sdk", {"cmake"}, t0);
        r.stderr_text = "toolchain_not_found: the Raspberry Pi Pico SDK is not set up "
                        "(Chudware's setup installs it; PICO_SDK_PATH can name a pico-sdk 2.x checkout)";
        return r;
    }

    std::string generator = which("ninja").empty() ? "Unix Makefiles" : "Ninja";
    std::vector<std::string> configure = {
        "cmake", "-S", root.string(), "-B", build_dir.string(), "-G", generator,
        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON", "-DPICO_SDK_PATH=" + sdk.sdk.generic_u8string(),
    };
    if (!sdk.tinyusb.empty())
        configure.push_back("-DPICO_TINYUSB_PATH=" + sdk.tinyusb.generic_u8string());
    if (!sdk.picotool_dir.empty())
        configure.push_back("-Dpicotool_DIR=" + sdk.picotool_dir.generic_u8string());

    BuildResult r = configure_and_build(configure, root, build_dir, timeout_s, t0);
    r.artifacts = nlohmann::json::array();
    // The project's own outputs sit at the top of the build folder; the SDK's boot stage 2
    // ELF is further down and is not one of them.
    std::vector<fs::path> elves;
    std::error_code ec;
    for (fs::directory_iterator it(build_dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".elf" && it->is_regular_file(ec)) elves.push_back(it->path());
    std::sort(elves.begin(), elves.end());
    if (r.returncode != 0 || elves.empty()) {
        r.success = false;
        return r;
    }
    const fs::path elf = elves.front();
    fs::path stem = elf;
    stem.replace_extension();
    const std::pair<const char*, fs::path> outputs[] = {
        {"elf", elf},
        {"uf2", fs::path(stem).concat(".uf2")},
        {"bin", fs::path(stem).concat(".bin")},
        {"hex", fs::path(stem).concat(".hex")},
        {"map", fs::path(elf).concat(".map")},
    };
    for (const auto& [kind, path] : outputs) {
        if (!fs::is_regular_file(path, ec)) continue;
        const auto bytes = fs::file_size(path, ec);
        r.artifacts->push_back({{"kind", kind}, {"path", path.u8string()},
                                {"bytes", ec ? nlohmann::json(nullptr) : nlohmann::json(bytes)}});
    }
    r.elf_path = elf.u8string();
    if (fs::is_regular_file(outputs[1].second, ec)) r.uf2_path = outputs[1].second.u8string();
    if (fs::is_regular_file(outputs[4].second, ec)) r.map_path = outputs[4].second.u8string();
    if (!r.uf2_path)
        r.warnings.push_back("warning: no UF2 image: picotool is missing, so only the ELF was built");
    r.success = true;
    return r;
}

BuildResult build_espidf(const Project& project, double timeout_s) {
    auto t0 = std::chrono::steady_clock::now();
    fs::path root = project.root_dir();
    if (which("idf.py").empty()) return not_found("idf.py", {"idf.py", "build"}, t0);
    std::vector<std::string> cmd = {"idf.py", "-C", root.string(), "build"};
    BuildResult r = run_build(cmd, root, timeout_s, t0);
    r.elf_path = first_glob(project.build_path(), {".elf", ".bin"});
    r.map_path = first_glob(project.build_path(), {".map"});
    r.success = (r.returncode == 0 && r.elf_path.has_value());
    return r;
}

BuildResult build_arduino(const Project& project, double timeout_s) {
    auto t0 = std::chrono::steady_clock::now();
    fs::path root = project.root_dir();
    if (which("arduino-cli").empty())
        return not_found("arduino-cli", {"arduino-cli", "compile"}, t0);
    fs::path out_dir = project.build_path();
    std::vector<std::string> cmd = {"arduino-cli"};
    // The copy setup installed carries its own configuration, with the AVR core beside it.
    const fs::path config = fs::u8path(which("arduino-cli")).parent_path() / "arduino-cli.yaml";
    if (std::error_code ec; fs::is_regular_file(config, ec)) {
        cmd.push_back("--config-file");
        cmd.push_back(config.u8string());
    }
    for (const std::string& part : {
        std::string("compile"), std::string("--fqbn"), project.mcu_family,
        std::string("--output-dir"), out_dir.string(), root.string()})
        cmd.push_back(part);
    BuildResult r = run_build(cmd, root, timeout_s, t0);
    r.elf_path = first_glob(out_dir, {".elf", ".bin", ".hex"});
    r.map_path = first_glob(out_dir, {".map"});
    r.success = (r.returncode == 0 && r.elf_path.has_value());
    return r;
}

}  // namespace

nlohmann::json BuildResult::to_dict() const {
    nlohmann::json out = {
        {"success", success},
        {"elf_path", elf_path ? nlohmann::json(*elf_path) : nlohmann::json(nullptr)},
        {"map_path", map_path ? nlohmann::json(*map_path) : nlohmann::json(nullptr)},
        {"stderr", stderr_text},
        {"warnings", warnings},
        {"returncode", returncode},
        {"cmd", cmd},
        {"ms", std::round(ms * 100.0) / 100.0},
    };
    if (artifacts) {
        out["uf2_path"] = uf2_path ? nlohmann::json(*uf2_path) : nlohmann::json(nullptr);
        out["artifacts"] = *artifacts;
    }
    return out;
}

BuildResult build(const Project& project, double timeout_s) {
    if (project.toolchain == "cmake") return build_cmake(project, timeout_s);
    if (project.toolchain == "espidf") return build_espidf(project, timeout_s);
    if (project.toolchain == "arduino") return build_arduino(project, timeout_s);
    if (project.toolchain == "pico-sdk") return build_pico(project, timeout_s);
    // project.new_project validates the toolchain; a hand-edited sidecar is a
    // graceful toolchain_not_found rather than a crash.
    BuildResult r;
    r.success = false;
    r.returncode = -1;
    r.stderr_text = "toolchain_not_found: unknown toolchain '" + project.toolchain + "'";
    return r;
}

}  // namespace chudware::firmware
