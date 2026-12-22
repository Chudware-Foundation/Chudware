#include "firmware/provision.h"

#include <algorithm>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "firmware/platform_db.h"
#include "firmware/rp2.h"
#include "firmware/subprocess.h"
#include "util/managed_tools.h"

namespace chudware::firmware {
namespace {

constexpr double kVersionTimeoutS = 5.0;

struct ToolDescriptor {
    std::vector<std::string> aliases;
    std::vector<std::string> version_args;
    std::vector<std::string> unlocks;
    std::string install_hint;
};

// Mirrors provision.FW_TOOL_DESCRIPTORS (insertion order matters for JSON
// key order parity — nlohmann::json sorts keys, so only content matters).
const std::vector<std::pair<std::string, ToolDescriptor>> kToolDescriptors = {
    {"cmake", {{"cmake"}, {"--version"}, {"build:cortex-m"},
               "Install CMake: `sudo dnf install cmake` (or `sudo apt install cmake`)."}},
    {"ninja", {{"ninja"}, {"--version"}, {"build:cortex-m (faster generator; optional)"},
               "Install Ninja: `sudo dnf install ninja-build` (or `sudo apt install ninja-build`)."}},
    {"arm-none-eabi-gcc", {{"arm-none-eabi-gcc"}, {"--version"}, {"build:cortex-m"},
                           "Install the ARM cross-toolchain: `sudo dnf install arm-none-eabi-gcc-cs "
                           "arm-none-eabi-newlib` (or `sudo apt install gcc-arm-none-eabi`)."}},
    {"renode", {{"renode"}, {"--version"},
                {"emulate:cortex-m (stm32f4/stm32f1/nrf52 full, rp2040 minimal)"},
                "Install Renode from https://renode.io/#downloads (portable tarball or "
                "`sudo dnf copr enable ...`); put `renode` on PATH."}},
    {"qemu-system-arm", {{"qemu-system-arm"}, {"--version"},
                         {"emulate:cortex-m (fallback when Renode absent)"},
                         "Install QEMU ARM: `sudo dnf install qemu-system-arm` (or `sudo apt install qemu-system-arm`)."}},
    {"picotool", {{"picotool"}, {"version"}, {"build:rp2 (UF2 images)"},
                  "picotool is not set up yet; Chudware's setup installs it (developers can put "
                  "picotool 2.x on PATH)."}},
    {"probe-rs", {{"probe-rs"}, {"--version"}, {"flash:cortex-m", "debug:cortex-m"},
                  "Install probe-rs: `cargo install probe-rs-tools` (MIT/Apache-2.0)."}},
    {"esptool", {{"esptool.py", "esptool"}, {"version"}, {"flash:esp32"},
                 "Install esptool: `pip install esptool` (GPL-2.0+, subprocess-only)."}},
    {"idf.py", {{"idf.py"}, {"--version"}, {"build:esp32"},
                "Install ESP-IDF (Apache-2.0): https://docs.espressif.com/projects/esp-idf/ "
                "then `. ./export.sh` so idf.py is on PATH."}},
    {"arduino-cli", {{"arduino-cli"}, {"version"}, {"build:avr"},
                     "Install arduino-cli: https://arduino.github.io/arduino-cli/ (GPL-3, subprocess-only)."}},
    {"avrdude", {{"avrdude"}, {"-v"}, {"flash:avr"},
                 "Install avrdude: `sudo dnf install avrdude` (or `sudo apt install avrdude`)."}},
    {"openocd", {{"openocd"}, {"--version"}, {"debug:cortex-m (via gdb/MI)"},
                 "Install OpenOCD: `sudo dnf install openocd` (or `sudo apt install openocd`)."}},
    {"arm-none-eabi-gdb", {{"arm-none-eabi-gdb"}, {"--version"}, {"debug:cortex-m (via gdb/MI)"},
                           "Install the ARM gdb: `sudo dnf install arm-none-eabi-gdb` (or "
                           "`sudo apt install gdb-multiarch` as a cross-capable fallback)."}},
    {"avr-gdb", {{"avr-gdb"}, {"--version"}, {"debug:avr (via simavr + gdb/MI)"},
                "Install avr-gdb: `sudo dnf install avr-gdb` (or `sudo apt install gdb-avr`)."}},
    {"simavr", {{"simavr"}, {"--version"}, {"emulate:avr", "debug:avr (via simavr + gdb/MI)"},
               "Install simavr: `sudo dnf install simavr` (or `sudo apt install simavr`); "
               "GPL/LGPL dual-licensed per-file, subprocess-only here."}},
};

// MCU family capability rules (mirrors provision.FW_FAMILY_RULES).
struct FamilyRule {
    std::vector<std::string> all_of;
    std::vector<std::string> any_of;
};
const std::vector<std::pair<std::string, std::vector<std::pair<std::string, FamilyRule>>>>
    kFamilyRules = {
        {"cortex-m",
         {{"can_build", {{"cmake", "arm-none-eabi-gcc"}, {}}},
          {"can_emulate", {{}, {"renode", "qemu-system-arm"}}},
          {"can_flash", {{"probe-rs"}, {}}},
          {"can_debug_gdb", {{"openocd", "arm-none-eabi-gdb"}, {}}}}},
        {"esp32",
         {{"can_build", {{"idf.py"}, {}}},
          {"can_emulate", {{}, {}}},  // no emulation path for ESP32 (design decision)
          {"can_flash", {{"esptool"}, {}}}}},
        // RP2040 / RP2350 with the Pico SDK; can_build also needs the SDK and picotool,
        // which add_rp2_status finds where setup puts them as well as on PATH.
        {"rp2",
         {{"can_build", {{"cmake", "arm-none-eabi-gcc"}, {}}},
          {"can_emulate", {{}, {"renode"}}},  // RP2040 only, minimal; nothing for RP2350
          {"can_flash", {{"probe-rs"}, {}}}}},
        {"avr",
         {{"can_build", {{"arduino-cli"}, {}}},
          {"can_emulate", {{}, {"simavr"}}},
          {"can_flash", {{"avrdude"}, {}}},
          {"can_debug_gdb", {{"simavr", "avr-gdb"}, {}}}}},
};

// The 8 core tools that drive `missing` + banners.
const char* kCoreTools[] = {"cmake", "ninja", "arm-none-eabi-gcc", "renode",
                            "qemu-system-arm", "probe-rs", "esptool", "avrdude"};

const ToolDescriptor* descriptor_for(const std::string& name) {
    for (const auto& [n, d] : kToolDescriptors)
        if (n == name) return &d;
    return nullptr;
}

std::string which_tool(const std::string& name) {
    const ToolDescriptor* d = descriptor_for(name);
    if (!d) return "";
    for (const auto& alias : d->aliases) {
        std::string path = which(alias);
        if (!path.empty()) return path;
    }
    return "";
}

const std::regex kVersionRe(R"(\d+\.\d+(?:\.\d+)?(?:[-+~][\w.]+)?)");

// The rest are the firmware gaps in scripts/release_tools.json.
bool setUpByChudware(const std::string& tool) {
    return tool != "idf.py" && tool != "simavr" && tool != "avr-gdb";
}

// Best-effort `<tool> --version` → short version string. Never throws.
nlohmann::json probe_version(const std::string& path, const std::vector<std::string>& args) {
    std::vector<std::string> argv = {path};
    argv.insert(argv.end(), args.begin(), args.end());
    RunResult rr = run_capture(argv, "", kVersionTimeoutS);
    std::string text = rr.stdout_text + rr.stderr_text;
    std::string first;
    std::string line;
    std::istringstream in(text);
    while (std::getline(in, line)) {
        size_t b = line.find_first_not_of(" \t\r");
        if (b != std::string::npos) {
            size_t e = line.find_last_not_of(" \t\r");
            first = line.substr(b, e - b + 1);
            break;
        }
    }
    if (first.empty()) return nullptr;
    std::smatch m;
    if (std::regex_search(first, m, kVersionRe)) return m.str();
    return first.substr(0, 80);
}

// probe_version, remembered until the program file changes: the Firmware workspace asks every
// 15 s, and some tools take seconds to start. A probe that got no answer is tried again.
nlohmann::json cached_version(const std::string& path, const std::vector<std::string>& args) {
    struct Entry {
        std::filesystem::file_time_type modified;
        nlohmann::json version;
    };
    static std::mutex mutex;
    static std::map<std::string, Entry> cache;
    std::error_code ec;
    const auto modified = std::filesystem::last_write_time(std::filesystem::u8path(path), ec);
    if (ec) return probe_version(path, args);
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = cache.find(path);
        if (it != cache.end() && it->second.modified == modified) return it->second.version;
    }
    nlohmann::json version = probe_version(path, args);
    if (!version.is_null()) {
        std::lock_guard<std::mutex> lock(mutex);
        cache[path] = {modified, version};
    }
    return version;
}

// What families.rp2 adds to the tool rollup: the SDK, which is a source tree rather than
// a program on PATH, and the boards fw_new_project scaffolds.
void add_rp2_status(nlohmann::json& rp2) {
    const PicoSdk sdk = locate_pico_sdk();
    const bool usable = !sdk.sdk.empty() && sdk_major(sdk.version) >= 2;
    const auto path = [](const std::filesystem::path& p) {
        return p.empty() ? nlohmann::json(nullptr) : nlohmann::json(p.u8string());
    };
    rp2["sdk"] = {
        {"found", usable},
        {"path", path(sdk.sdk)},
        {"version", sdk.version.empty() ? nlohmann::json(nullptr) : nlohmann::json(sdk.version)},
        {"source", sdk.source.empty() ? nlohmann::json(nullptr) : nlohmann::json(sdk.source)},
        {"tinyusb", path(sdk.tinyusb)},
        {"picotool_dir", path(sdk.picotool_dir)},
    };
    rp2["usb_stdio"] = !sdk.tinyusb.empty();
    rp2["boards"] = rp2_boards();
    auto missing = rp2["missing"].get<std::vector<std::string>>();
    if (!usable) missing.push_back("pico-sdk");
    if (!sdk.picotool) missing.push_back("picotool");
    // The SDK's toolchain file wants the C++ compiler too, which some distributions
    // package apart from arm-none-eabi-gcc.
    const bool cxx = !which("arm-none-eabi-g++").empty();
    if (!cxx) missing.push_back("arm-none-eabi-g++");
    std::sort(missing.begin(), missing.end());
    rp2["missing"] = missing;
    rp2["can_build"] = rp2.value("can_build", false) && usable && sdk.picotool && cxx;
    rp2["notes"] = "fw_new_project(mcu_family=<board>) scaffolds a pico-sdk project; fw_build "
                   "returns the ELF and the UF2. Emulation is the minimal Renode RP2040 platform "
                   "(bare-metal UART only), none for RP2350. Wi-Fi/Bluetooth (cyw43-driver, "
                   "lwIP, BTstack) are not set up: pico_w / pico2_w build without them.";
}

}  // namespace

nlohmann::json fw_status(bool versions) {
    nlohmann::json tools = nlohmann::json::object();
    // All at once: one after another, a few slow starts add up past the caller's timeout.
    std::map<std::string, std::future<nlohmann::json>> probes;
    for (const auto& [name, d] : kToolDescriptors) {
        std::string path = which_tool(name);
        if (versions && !path.empty())
            probes[name] = std::async(std::launch::async, cached_version, path, d.version_args);
        tools[name] = {
            {"found", !path.empty()},
            {"path", path.empty() ? nlohmann::json(nullptr) : nlohmann::json(path)},
            {"version", nullptr},
            {"install_hint", !path.empty()          ? std::string()
                             : setUpByChudware(name) ? chudware::platform::toolNotReady(name, d.install_hint)
                                                     : d.install_hint},
            {"unlocks", d.unlocks},
        };
    }
    for (auto& [name, probe] : probes) tools[name]["version"] = probe.get();

    auto found = [&tools](const std::string& n) {
        return tools.contains(n) && tools[n].value("found", false);
    };

    nlohmann::json families = nlohmann::json::object();
    for (const auto& [family, caps] : kFamilyRules) {
        nlohmann::json entry = nlohmann::json::object();
        std::vector<std::string> missing;
        for (const auto& [cap, rule] : caps) {
            bool ok = false;
            if (!rule.all_of.empty()) {
                ok = true;
                for (const auto& t : rule.all_of) ok = ok && found(t);
            }
            if (!rule.any_of.empty()) {
                for (const auto& t : rule.any_of) ok = ok || found(t);
            }
            // capability with no provisioned path → false (empty all_of + any_of)
            entry[cap] = ok;
            if (!ok) {
                for (const auto& t : rule.all_of)
                    if (!found(t)) missing.push_back(t);
                for (const auto& t : rule.any_of)
                    if (!found(t)) missing.push_back(t);
            }
        }
        std::sort(missing.begin(), missing.end());
        missing.erase(std::unique(missing.begin(), missing.end()), missing.end());
        entry["missing"] = missing;
        families[family] = entry;
    }
    add_rp2_status(families["rp2"]);

    nlohmann::json missing_core = nlohmann::json::array();
    for (const char* t : kCoreTools)
        if (!found(t)) missing_core.push_back(t);

    nlohmann::json banners = nlohmann::json::array();
    if (!families["cortex-m"].value("can_build", false))
        banners.push_back(chudware::platform::toolNotReady("The Arm compiler",
            "Cortex-M builds unavailable: install cmake + arm-none-eabi-gcc (see tools[*].install_hint)."));
    if (!families["cortex-m"].value("can_emulate", false))
        banners.push_back(chudware::platform::toolNotReady("The firmware emulator",
            "Firmware emulation unavailable: install Renode (preferred) or qemu-system-arm."));
    if (!families["cortex-m"].value("can_flash", false))
        banners.push_back(chudware::platform::toolNotReady("The Cortex-M flashing tool",
            "Cortex-M flashing unavailable: `cargo install probe-rs-tools`."));
    if (!families["esp32"].value("can_flash", false))
        banners.push_back(chudware::platform::toolNotReady("The ESP32 flashing tool",
            "ESP32 flashing unavailable: `pip install esptool`."));
    if (!families["rp2"].value("can_build", false) && families["cortex-m"].value("can_build", false)) {
        if (!families["rp2"]["sdk"].value("found", false))
            banners.push_back(chudware::platform::toolNotReady("The Raspberry Pi Pico SDK",
                "RP2040/RP2350 builds unavailable: the Pico SDK is not set up yet (Chudware's "
                "setup installs it; developers can set PICO_SDK_PATH to a pico-sdk 2.x checkout).",
                "PICO_SDK_PATH"));
        else
            banners.push_back(chudware::platform::toolNotReady("picotool",
                "RP2040/RP2350 builds unavailable: picotool, which writes the UF2 image, is not "
                "set up yet (Chudware's setup installs it)."));
    }
    if (!families["avr"].value("can_flash", false))
        banners.push_back(chudware::platform::toolNotReady("The AVR flashing tool",
            "AVR flashing unavailable: install avrdude "
            "(`sudo dnf install avrdude` / `sudo apt install avrdude`)."));

    return {
        {"ok", true},
        {"tools", tools},
        {"families", families},
        {"platforms", capability_matrix()},
        {"banners", banners},
        {"missing", missing_core},
    };
}

}  // namespace chudware::firmware
