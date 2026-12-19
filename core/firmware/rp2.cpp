#include "firmware/rp2.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>
#include <system_error>

#include "firmware/subprocess.h"
#include "util/managed_tools.h"
#include "util/platform_paths.h"

namespace chudware::firmware {
namespace {

namespace fs = std::filesystem;

const std::vector<Rp2Board> kBoards = {
    {"pico", "RP2040", "pico", false},
    {"pico_w", "RP2040", "pico_w", false},
    {"pico2", "RP2350A", "pico2", false},
    {"pico2_w", "RP2350A", "pico2_w", false},
    {"rp2350b", "RP2350B", "chudware_rp2350b", true},
};

// A chip name stands for its reference board.
const std::vector<std::pair<std::string, std::string>> kChipAliases = {
    {"rp2040", "pico"},
    {"rp2350", "pico2"},
    {"rp2350a", "pico2"},
};

std::string normalized(const std::string& text) {
    std::string key;
    for (unsigned char c : text) {
        if (std::isspace(c)) continue;
        key += c == '-' ? '_' : static_cast<char>(std::tolower(c));
    }
    return key;
}

bool is_file(const fs::path& path) {
    std::error_code ec;
    return !path.empty() && fs::is_regular_file(path, ec);
}

std::string sdk_version(const fs::path& sdk) {
    std::ifstream in(sdk / "pico_sdk_version.cmake", std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    const std::string body = text.str();
    std::string version;
    for (const char* part : {"MAJOR", "MINOR", "REVISION"}) {
        std::smatch m;
        const std::regex re(std::string(R"(set\(PICO_SDK_VERSION_)") + part + R"(\s+(\d+)\))");
        if (!std::regex_search(body, m, re)) return "";
        version += (version.empty() ? "" : ".") + m[1].str();
    }
    return version;
}

const char* kCMakeLists = R"CHUDWARE_TMPL(# Raspberry Pi Pico SDK firmware — Chudware firmware template (pico-sdk, @BOARD@ / @CHIP@).
#
# fw_build configures it with the Pico SDK that Chudware's setup installed (or $PICO_SDK_PATH):
#   cmake -S . -B build -G Ninja -DPICO_SDK_PATH=<sdk> [-DPICO_TINYUSB_PATH=<tinyusb>]
#         [-Dpicotool_DIR=<picotool>]
# then `cmake --build build` writes build/firmware.elf, firmware.uf2 (copy it onto the
# board's BOOTSEL drive), firmware.bin, firmware.hex and firmware.elf.map.
cmake_minimum_required(VERSION 3.13)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE BOOL "" FORCE)

# The board header picks the chip: it sets PICO_PLATFORM (rp2040, or rp2350 for the Arm cores).
set(PICO_BOARD @PICO_BOARD@)
@BOARD_DIRS@
if (NOT PICO_SDK_PATH AND DEFINED ENV{PICO_SDK_PATH})
    set(PICO_SDK_PATH $ENV{PICO_SDK_PATH})
endif()
include(${PICO_SDK_PATH}/pico_sdk_init.cmake)

project(firmware C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
pico_sdk_init()

add_executable(firmware
    src/main.c
)
# pinmap.h (generated from a linked ECAD board) lands in ${CMAKE_BINARY_DIR}/include.
target_include_directories(firmware PRIVATE include ${CMAKE_BINARY_DIR}/include)
target_link_libraries(firmware pico_stdlib)

# printf goes to UART0 and, when TinyUSB is set up, to the USB CDC serial port too.
pico_enable_stdio_uart(firmware 1)
if (TARGET tinyusb_device)
    pico_enable_stdio_usb(firmware 1)
else()
    message(WARNING "TinyUSB is not set up: stdio goes to the UART only")
endif()

pico_add_extra_outputs(firmware)
)CHUDWARE_TMPL";

const char* kMainC = R"CHUDWARE_TMPL(/* Blink + stdio hello — Chudware firmware template (pico-sdk, @BOARD@ / @CHIP@).
 *
 * printf goes to UART0 (115200 8N1 on the board's default UART pins) and, when TinyUSB is
 * set up, to the USB CDC serial port. The LED blinks on boards that wire one to a GPIO
 * (PICO_DEFAULT_LED_PIN); on pico_w / pico2_w it hangs off the wireless chip instead.
 */
#include <stdio.h>

#include "pico/stdlib.h"

int main(void)
{
    stdio_init_all();
#ifdef PICO_DEFAULT_LED_PIN
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
#endif
    for (unsigned tick = 0;; ++tick) {
#ifdef PICO_DEFAULT_LED_PIN
        gpio_put(PICO_DEFAULT_LED_PIN, tick & 1u);
#endif
        printf("hello from @BOARD@, tick %u\n", tick);
        sleep_ms(500);
    }
}
)CHUDWARE_TMPL";

const char* kRp2350bHeader = R"CHUDWARE_TMPL(/* Generic RP2350B board — Chudware firmware template (pico-sdk).
 *
 * The RP2350B is the QFN-80 package, with 48 GPIOs. Edit this header to match the board:
 * the flash size, the UART used for stdio and any LED. The project's CMakeLists.txt adds
 * this folder to PICO_BOARD_HEADER_DIRS, so PICO_BOARD chudware_rp2350b resolves here.
 *
 * Layout adapted from the Pico SDK's boards/pico2.h:
 * Copyright (c) 2020 Raspberry Pi (Trading) Ltd.
 * SPDX-License-Identifier: BSD-3-Clause
 */
#ifndef _BOARDS_CHUDWARE_RP2350B_H
#define _BOARDS_CHUDWARE_RP2350B_H

pico_board_cmake_set(PICO_PLATFORM, rp2350)

#define PICO_RP2350A 0

#ifndef PICO_DEFAULT_UART
#define PICO_DEFAULT_UART 0
#endif
#ifndef PICO_DEFAULT_UART_TX_PIN
#define PICO_DEFAULT_UART_TX_PIN 0
#endif
#ifndef PICO_DEFAULT_UART_RX_PIN
#define PICO_DEFAULT_UART_RX_PIN 1
#endif

/* No LED here: define PICO_DEFAULT_LED_PIN when the board has one on a GPIO. */

#define PICO_BOOT_STAGE2_CHOOSE_W25Q080 1
#ifndef PICO_FLASH_SPI_CLKDIV
#define PICO_FLASH_SPI_CLKDIV 2
#endif

pico_board_cmake_set_default(PICO_FLASH_SIZE_BYTES, (4 * 1024 * 1024))
#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES (4 * 1024 * 1024)
#endif

pico_board_cmake_set_default(PICO_RP2350_A2_SUPPORTED, 1)
#ifndef PICO_RP2350_A2_SUPPORTED
#define PICO_RP2350_A2_SUPPORTED 1
#endif

#endif
)CHUDWARE_TMPL";

std::string fill(std::string text, const Rp2Board& board) {
    const std::vector<std::pair<std::string, std::string>> values = {
        {"@BOARD@", board.board},
        {"@CHIP@", board.chip},
        {"@PICO_BOARD@", board.pico_board},
        {"@BOARD_DIRS@", board.own_header
             ? "list(APPEND PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards)\n" : ""},
    };
    for (const auto& [key, value] : values) {
        for (size_t at = text.find(key); at != std::string::npos; at = text.find(key, at + value.size()))
            text.replace(at, key.size(), value);
    }
    return text;
}

}  // namespace

std::optional<Rp2Board> rp2_board(const std::string& mcu_family) {
    std::string key = normalized(mcu_family);
    for (const auto& [chip, board] : kChipAliases)
        if (key == chip) key = board;
    for (const auto& board : kBoards)
        if (board.board == key) return board;
    return std::nullopt;
}

nlohmann::json rp2_boards() {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& b : kBoards)
        out.push_back({{"board", b.board}, {"chip", b.chip}, {"pico_board", b.pico_board}});
    return out;
}

int sdk_major(const std::string& version) {
    if (version.empty() || !std::isdigit(static_cast<unsigned char>(version[0]))) return -1;
    return std::atoi(version.c_str());
}

PicoSdk locate_pico_sdk() {
    PicoSdk out;
    const fs::path tools = chudware::platform::managedToolsRoot();
    const auto sdk_at = [](const fs::path& p) { return is_file(p / "pico_sdk_init.cmake"); };
    const auto tinyusb_at = [](const fs::path& p) { return is_file(p / "src" / "tusb.h"); };
    const auto env = [](const char* name) {
        return fs::u8path(chudware::platform::environmentUtf8(name));
    };

    if (!tools.empty() && sdk_at(tools / "pico-sdk")) {
        out.sdk = tools / "pico-sdk";
        out.source = "setup";
    } else if (const fs::path own = env("PICO_SDK_PATH"); !own.empty() && sdk_at(own)) {
        out.sdk = own;
        out.source = "PICO_SDK_PATH";
    }
    if (!out.sdk.empty()) {
        out.version = sdk_version(out.sdk);
        // A git checkout with its submodules carries the TinyUSB it was released with.
        if (tinyusb_at(out.sdk / "lib" / "tinyusb")) out.tinyusb = out.sdk / "lib" / "tinyusb";
    }
    if (out.tinyusb.empty() && !tools.empty() && tinyusb_at(tools / "tinyusb"))
        out.tinyusb = tools / "tinyusb";
    if (const fs::path own = env("PICO_TINYUSB_PATH"); out.tinyusb.empty() && !own.empty() && tinyusb_at(own))
        out.tinyusb = own;

    if (!tools.empty() && is_file(tools / "picotool" / "picotool" / "picotoolConfig.cmake")) {
        out.picotool_dir = tools / "picotool" / "picotool";
        out.picotool = true;
    } else {
        // An installed picotool brings its CMake package beside it, which the SDK finds.
        out.picotool = !which("picotool").empty();
    }
    return out;
}

std::vector<TemplateFile> pico_template_files(const Rp2Board& board) {
    std::vector<TemplateFile> files = {
        {"CMakeLists.txt", fill(kCMakeLists, board)},
        {"src/main.c", fill(kMainC, board)},
    };
    for (const auto& tf : cmake_arm_template_files())
        if (tf.relpath.rfind("include/", 0) == 0) files.push_back(tf);
    if (board.own_header) files.push_back({"boards/" + board.pico_board + ".h", kRp2350bHeader});
    return files;
}

}  // namespace chudware::firmware
