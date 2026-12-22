// The repository's read-only data files that the GUI reads itself, such as the material library.
#pragma once

#include "../bootstrap.h"

#include <fstream>
#include <string>

// Where `relative` (a path from the repository root, listed in packaging/sidecar_data.py) is on
// this machine. A package holds these files once, inside the bundled Python runtime; appDir()
// does not find them there, because it looks for a folder to run the source worker from.
// The package's own copy comes first: %APPDATA%/Chudware/app can be left over from an old release.
inline std::string runtimeDataFile(const std::string& relative) {
    for (const char* app : {"/sidecars/python/app/",          // packaging/windows/build_sidecars.ps1
                            "/../lib/chudware-python/app/"}) {  // packaging/linux/build_appimage.sh
        std::string path = exeDir() + app + relative;
        if (std::ifstream(path)) return path;
    }
    return appDir() + "/" + relative;
}
