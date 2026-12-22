#pragma once

#include <filesystem>
#include <functional>
#include <string>

namespace chudware::update {

struct StoreOffer {
    bool available = false;
    std::string version;  // Chudware's own version; empty when the Store does not name it
};

// How the Microsoft Store version updates: the Store finds, downloads, verifies and installs the
// package. Windows closes the app for that, and the update helper opens it again. Functions rather
// than direct calls, because the Store answers only an app it installed itself; tests pass their own.
// Each returns false with `error` set when it did not finish.
struct StoreApi {
    std::function<bool(StoreOffer& offer, std::string& error)> check;
    // Downloads without any dialog. The Store refuses when the user turned its automatic updates
    // off or the connection is metered; install() downloads then.
    std::function<bool(const std::function<void(int)>& percent,
                       const std::function<bool()>& stop, std::string& error)> download;
    // Ends this process when it works, so it only returns after a failure.
    std::function<bool(const std::string& version, const std::filesystem::path& document,
                       std::string& error)> install;
};

#if defined(_WIN32)
// Whether the Store installed this copy. A package installed by hand has the same identity, but
// the Store does not offer it updates.
bool installedFromStore();
StoreApi windowsStore();

// Starts the update helper, which opens the app with `document` once Windows closed it and
// installed another version. Returns the helper's process handle, null when it did not start.
void* startStoreReopener(const std::string& version, const std::filesystem::path& document);
#endif

}  // namespace chudware::update
