// Time the installed-payload checks on a real installation (.github/workflows/windows-sidecars.yml).
//
//   time_payload_check <root> <manifest> <signature>
//
// In the order a packaged GUI meets them: its own Startup check, then the ProtectedOperation
// check before a local worker spawn, both unpinned; then the pinned Startup check that hostd
// and the GUI run, and the ProtectedOperation check after it, which reuses those pins.
#include "security/integrity.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>

namespace fs = std::filesystem;
namespace sec = chudware::security;

int wmain(int argc, wchar_t** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: time_payload_check <root> <manifest> <signature>\n");
        return 2;
    }
    const fs::path root = argv[1], manifest = argv[2], signature = argv[3];
    const fs::path gui = root / "chudware.exe", hostd = root / "chudware-hostd.exe";
    bool ok = true;
    const auto timed = [&](const char* label, const std::function<sec::IntegrityResult()>& check) {
        const auto start = std::chrono::steady_clock::now();
        const sec::IntegrityResult result = check();
        const std::chrono::duration<double> took = std::chrono::steady_clock::now() - start;
        std::uintmax_t bytes = 0;
        for (const auto& file : result.files) {
            std::error_code ec;
            const auto size = fs::file_size(root / fs::u8path(file.path), ec);
            if (!ec) bytes += size;
        }
        std::printf("%-44s %s in %6.2f s: %zu files, %.2f GB\n", label,
                    result.ok ? "ok" : sec::integrityReasonName(result.reason), took.count(),
                    result.files.size(), static_cast<double>(bytes) / 1e9);
        if (!result.ok) std::printf("  %s\n", result.detail.c_str());
        ok = ok && result.ok;
    };
    timed("Startup, unpinned", [&] {
        return sec::verifyPayloadManifest(root, manifest, signature, sec::VerifyMode::Startup, gui);
    });
    timed("ProtectedOperation, unpinned", [&] {
        return sec::verifyPayloadManifest(root, manifest, signature,
                                          sec::VerifyMode::ProtectedOperation, gui);
    });
    timed("Startup, pinned (hostd)", [&] {
        return sec::verifyPayloadManifestPinned(root, manifest, signature, hostd);
    });
    timed("ProtectedOperation after the pinned Startup", [&] {
        return sec::verifyPayloadManifest(root, manifest, signature,
                                          sec::VerifyMode::ProtectedOperation, gui);
    });
    return ok ? 0 : 1;
}
