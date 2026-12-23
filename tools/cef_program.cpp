// cef_program <bootstrap.exe> <program.exe>
//
// Makes a Windows program out of CEF's bootstrap executable: a copy that has this tool's own
// icons, version and manifest, and the 8 MB main-thread stack Chudware's programs have
// (host/cmake/cef.cmake links those resources into the tool, one tool per program).
#include <windows.h>

#include <imagehlp.h>

#include <cstdio>
#include <initializer_list>

namespace {

constexpr ULONGLONG kStackBytes = 8 * 1024 * 1024;

bool failed(const char* what) {
    std::fprintf(stderr, "cef_program: %s failed (error %lu)\n", what, GetLastError());
    return false;
}

struct Update {
    HANDLE handle;
    bool copy;   // copy this resource; otherwise delete it
};

BOOL CALLBACK onLanguage(HMODULE module, LPCSTR type, LPCSTR name, WORD language, LONG_PTR arg) {
    const auto& update = *reinterpret_cast<const Update*>(arg);
    if (!update.copy) return UpdateResourceA(update.handle, type, name, language, nullptr, 0);
    HRSRC found = FindResourceExA(module, type, name, language);
    HGLOBAL loaded = found ? LoadResource(module, found) : nullptr;
    return loaded && UpdateResourceA(update.handle, type, name, language, LockResource(loaded),
                                     SizeofResource(module, found));
}

BOOL CALLBACK onName(HMODULE module, LPCSTR type, LPSTR name, LONG_PTR arg) {
    return EnumResourceLanguagesA(module, type, name, onLanguage, arg);
}

bool forEachResource(HMODULE module, Update update) {
    for (LPCSTR type : {RT_ICON, RT_GROUP_ICON, RT_VERSION, RT_MANIFEST}) {
        if (EnumResourceNamesA(module, type, onName, reinterpret_cast<LONG_PTR>(&update))) continue;
        const DWORD error = GetLastError();
        if (error != ERROR_RESOURCE_TYPE_NOT_FOUND && error != ERROR_RESOURCE_DATA_NOT_FOUND)
            return failed(update.copy ? "copying resources" : "removing resources");
    }
    return true;
}

bool setResources(const char* bootstrap, const char* program) {
    HMODULE original = LoadLibraryExA(bootstrap, nullptr, LOAD_LIBRARY_AS_DATAFILE);
    if (!original) return failed("reading the bootstrap program");
    HANDLE update = BeginUpdateResourceA(program, FALSE);
    if (!update) return failed("opening the program's resources");
    const bool ok = forEachResource(original, {update, false}) &&
                    forEachResource(GetModuleHandleA(nullptr), {update, true});
    FreeLibrary(original);
    if (!EndUpdateResourceA(update, !ok)) return failed("writing the program's resources");
    return ok;
}

bool setStack(const char* program) {
    LOADED_IMAGE image{};
    if (!MapAndLoad(program, nullptr, &image, FALSE, FALSE)) return failed("mapping the program");
    auto& header = image.FileHeader->OptionalHeader;
    header.SizeOfStackReserve = kStackBytes;
    DWORD before = 0, after = 0;
    if (!CheckSumMappedFile(image.MappedAddress, image.SizeOfImage, &before, &after)) {
        UnMapAndLoad(&image);
        return failed("computing the checksum");
    }
    header.CheckSum = after;
    return UnMapAndLoad(&image) || failed("writing the program");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: cef_program <bootstrap.exe> <program.exe>\n");
        return 2;
    }
    if (!CopyFileA(argv[1], argv[2], FALSE)) return failed("copying the bootstrap program"), 1;
    SetFileAttributesA(argv[2], FILE_ATTRIBUTE_NORMAL);
    if (setResources(argv[1], argv[2]) && setStack(argv[2])) return 0;
    DeleteFileA(argv[2]);
    return 1;
}
