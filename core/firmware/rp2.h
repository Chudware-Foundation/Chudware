// RP2040 / RP2350 boards built with the Raspberry Pi Pico SDK (pico-sdk 2.x): which boards
// fw_new_project scaffolds, where the SDK and its helpers are, and the project template.
// The build itself is toolchains.cpp's "pico-sdk" backend (contracts/firmware_rpc.md §14).
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "firmware/templates.h"

namespace chudware::firmware {

struct Rp2Board {
    std::string board;       // what mcu_family names: pico, pico_w, pico2, pico2_w, rp2350b
    std::string chip;        // RP2040 | RP2350A | RP2350B
    std::string pico_board;  // the SDK's PICO_BOARD
    bool own_header = false; // the project carries boards/<pico_board>.h
};

// The board a project's mcu_family names, or nullopt when it is not an RP2 board. A bare
// chip name picks its reference board: rp2040 -> pico, rp2350 / rp2350a -> pico2.
std::optional<Rp2Board> rp2_board(const std::string& mcu_family);

// [{board, chip, pico_board}] for every board fw_new_project scaffolds.
nlohmann::json rp2_boards();

// Where the Pico SDK and its helpers are. Each path is empty when there is none.
struct PicoSdk {
    std::filesystem::path sdk;          // has pico_sdk_init.cmake
    std::string version;                // "2.3.1", "" when unknown
    std::string source;                 // "setup" | "PICO_SDK_PATH"
    std::filesystem::path tinyusb;      // has src/tusb.h; may be <sdk>/lib/tinyusb
    std::filesystem::path picotool_dir; // has picotoolConfig.cmake (for -Dpicotool_DIR)
    bool picotool = false;              // picotool_dir, or a picotool on PATH
};

// The copy setup installed (<tools>/pico-sdk, <tools>/tinyusb, <tools>/picotool) first, then
// $PICO_SDK_PATH / $PICO_TINYUSB_PATH and a picotool on PATH. Never throws.
PicoSdk locate_pico_sdk();

// Major version of a "2.3.1" string, or -1.
int sdk_major(const std::string& version);

// The pico-sdk project tree for `board`: CMakeLists.txt, src/main.c (blink + USB/UART
// stdio hello), include/, and boards/<pico_board>.h for a board without an SDK header.
std::vector<TemplateFile> pico_template_files(const Rp2Board& board);

}  // namespace chudware::firmware
