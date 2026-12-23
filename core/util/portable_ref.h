// File references that a saved document makes to other files, read and written the same way
// on Windows, Linux and macOS (contracts/doc_ops.md §45).
//
// Written form: '/' separators always. A target that shares a folder with the base is written
// relative to it ("parts/a.step+", "../parts/a.step+"). A target inside the project folder is
// also written relative to that folder (the caller stores it as `project_path`).
//
// Read form: whatever any OS wrote. Both '/' and '\' separate folders, so "..\parts\a.step+"
// saved on Windows means the same thing on Linux. "C:\...", "\\server\share\..." and
// "/home/..." are recognised as absolute on every OS, and only used as they are where they
// mean something. A drive-relative "C:a.step+" names no fixed place on any OS and is never
// resolved. A missing target is then looked for, in this order:
//   1. the stored path as written (relative to the base folder);
//   2. the same path matched without regard to letter case, on a case-sensitive disk
//      (not on Windows, whose own lookup already ignores letter case);
//   3. the project-relative path, against the project folder;
//   4. the file moved together with the project: the stored path's tails (longest first)
//      against the base folder and its ancestors. A bare file name is only tried in the
//      base folder itself, so an unrelated file of the same name higher up never wins.
// A case-insensitive match is taken only when exactly one entry matches.
//
// Opening a network path makes Windows sign in to the server it names, so a reference to a
// share or a device is not looked at (steps 1-2) unless the referring document is on that
// same share, or the user opened a file from it in this process (networkRefRefused).
//
// Header-only: the kernel (open/load/inspect) and the GUI explorer thumbnails share it.
#pragma once

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <vector>

namespace chudware::util {

struct StoredRef {
    enum class Kind { Empty, Relative, RootedNoDrive, Drive, Unc, DriveRelative };
    Kind kind = Kind::Empty;
    std::string root;                // "C:" for Drive and DriveRelative, "server/share" for Unc
    std::vector<std::string> parts;  // folders and file name, "." dropped, ".." kept
};

inline StoredRef parseStoredRef(const std::string& text) {
    StoredRef ref;
    if (text.empty()) return ref;
    auto sep = [](char c) { return c == '/' || c == '\\'; };
    std::vector<std::string> pieces;
    std::string cur;
    for (char c : text) {
        if (sep(c)) {
            if (!cur.empty()) pieces.push_back(std::move(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) pieces.push_back(std::move(cur));
    std::size_t first = 0;
    const bool lead_sep = sep(text[0]);
    const bool drive_letter =
        !lead_sep && text.size() >= 2 && text[1] == ':' && std::isalpha(static_cast<unsigned char>(text[0]));
    if (drive_letter && (text.size() == 2 || !sep(text[2]))) {
        // "C:a.step+": relative to whatever folder drive C: was in when it was written.
        ref.kind = StoredRef::Kind::DriveRelative;
        ref.root = std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])))) + ":";
        pieces[0].erase(0, 2);
        if (pieces[0].empty()) first = 1;
    } else if (text.size() >= 2 && sep(text[0]) && sep(text[1]) && pieces.size() >= 2) {
        ref.kind = StoredRef::Kind::Unc;
        ref.root = pieces[0] + "/" + pieces[1];
        first = 2;
    } else if (drive_letter) {
        ref.kind = StoredRef::Kind::Drive;
        ref.root = std::string(1, static_cast<char>(std::toupper(
                                      static_cast<unsigned char>(pieces[0][0])))) + ":";
        first = 1;
    } else if (lead_sep) {
        ref.kind = StoredRef::Kind::RootedNoDrive;
    } else {
        ref.kind = StoredRef::Kind::Relative;
    }
    for (std::size_t i = first; i < pieces.size(); ++i)
        if (pieces[i] != ".") ref.parts.push_back(pieces[i]);
    if (ref.parts.empty() && ref.kind == StoredRef::Kind::Relative) ref.kind = StoredRef::Kind::Empty;
    return ref;
}

// The stored reference as a path on this OS: relative ones joined to `base`. Empty when it
// is an absolute path that means nothing here (a drive or share path on Linux or macOS, a
// drive-less root path on Windows), a drive-relative one, or a relative one with no base.
inline std::filesystem::path storedRefHere(const StoredRef& ref, const std::filesystem::path& base) {
    namespace fs = std::filesystem;
    fs::path out;
    switch (ref.kind) {
    case StoredRef::Kind::Empty:
    case StoredRef::Kind::DriveRelative: return {};
    case StoredRef::Kind::Relative:
        if (base.empty()) return {};
        out = base;
        break;
#if defined(_WIN32)
    case StoredRef::Kind::Drive: out = fs::u8path(ref.root + "\\"); break;
    case StoredRef::Kind::Unc: out = fs::u8path("\\\\" + ref.root + "\\"); break;
    case StoredRef::Kind::RootedNoDrive: return {};
#else
    case StoredRef::Kind::RootedNoDrive: out = "/"; break;
    case StoredRef::Kind::Drive:
    case StoredRef::Kind::Unc: return {};
#endif
    }
    for (const auto& part : ref.parts) out /= fs::u8path(part);
    return out.lexically_normal();
}

// The "server/share" a path names, in any mix of separators and in lower case; "?" for a
// device path ("//?/", "//./" and the NT form) other than "//?/UNC/server/share"; empty for any other.
inline std::string networkShare(const std::string& text) {
    auto sep = [](char c) { return c == '/' || c == '\\'; };
    const bool nt = text.size() >= 4 && sep(text[0]) && text[1] == '?' && text[2] == '?' && sep(text[3]);
    if (!nt && (text.size() < 2 || !sep(text[0]) || !sep(text[1]))) return {};
    std::vector<std::string> names;
    std::string cur;
    for (std::size_t i = nt ? 4 : 2; i <= text.size() && names.size() < 4; ++i) {
        if (i < text.size() && !sep(text[i])) {
            cur.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(text[i]))));
        } else if (!cur.empty()) {
            names.push_back(std::move(cur));
            cur.clear();
        }
    }
    std::size_t at = 0;
    if (nt || (!names.empty() && (names[0] == "?" || names[0] == "."))) {
        at = nt ? 0 : 1;
        if (names.size() <= at || names[at] != "unc") return "?";
        ++at;
    }
    return (at < names.size() ? names[at] : std::string()) + "/" +
           (at + 1 < names.size() ? names[at + 1] : std::string());
}

namespace portable_ref_detail {
struct UserShares {
    std::mutex mutex;
    std::set<std::string> shares;
};
inline UserShares& userShares() {
    static UserShares shares;
    return shares;
}
}  // namespace portable_ref_detail

// The user named `path` (opened it, or inserted it as a component): files may refer to its
// share for the rest of this process. Never call it with a path read from a file.
inline void allowNetworkShareOf(const std::string& path) {
    const std::string share = networkShare(path);
    if (share.empty() || share == "?") return;
    auto& user = portable_ref_detail::userShares();
    std::lock_guard<std::mutex> lock(user.mutex);
    user.shares.insert(share);
}

// True for a reference, stored in a document of folder `base`, that must not be looked at.
inline bool networkRefRefused(const std::string& stored, const std::filesystem::path& base) {
    const std::string share = networkShare(stored);
    if (share.empty()) return false;
    if (share == "?") return true;
#if defined(__cpp_char8_t)
    const auto u8 = base.u8string();
    const std::string folder(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
    const std::string folder = base.u8string();
#endif
    if (networkShare(folder) == share) return false;
    auto& user = portable_ref_detail::userShares();
    std::lock_guard<std::mutex> lock(user.mutex);
    return user.shares.count(share) == 0;
}

inline std::string networkRefMessage(const std::string& stored) {
    return "'" + stored + "' is on a network share that this document is not on, so it was not "
           "opened. If you trust it, open a file from that share first, or put a copy beside "
           "the document.";
}

namespace portable_ref_detail {
inline std::string fold(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
inline bool isFile(const std::filesystem::path& p) {
    std::error_code ec;
    return std::filesystem::is_regular_file(p, ec);
}
// `dir` joined with `parts`, each part matched exactly or else as the only entry of its
// folder that differs from it in letter case only. Empty when nothing matches.
inline std::filesystem::path joinIgnoringCase(const std::filesystem::path& dir,
                                              const std::vector<std::string>& parts,
                                              std::size_t begin = 0) {
    namespace fs = std::filesystem;
    fs::path at = dir;
    for (std::size_t i = begin; i < parts.size(); ++i) {
        if (parts[i] == "..") { at = at.parent_path(); continue; }
        const fs::path exact = at / fs::u8path(parts[i]);
        std::error_code ec;
        if (fs::exists(exact, ec)) { at = exact; continue; }
#if defined(_WIN32)
        // Windows already matched it in any letter case: listing the folder finds nothing
        // more, and a moved-project search does that for every tail of the path in every
        // ancestor, ~2.8 ms per missing reference on a local disk (0.5 ms without).
        return {};
#else
        const std::string want = fold(parts[i]);
        fs::path match;
        int matches = 0;
        for (fs::directory_iterator it(at, ec), end; !ec && it != end; it.increment(ec)) {
#if defined(__cpp_char8_t)
            const auto u8 = it->path().filename().u8string();
            const std::string name(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
            const std::string name = it->path().filename().u8string();
#endif
            if (fold(name) == want && ++matches == 1) match = it->path();
            if (matches > 1) break;
        }
        if (matches != 1) return {};
        at = match;
#endif
    }
    return at;
}
// `target` relative to `base`, as lexically_relative, except that on Windows folder names
// match whatever their letter case: "c:\\proj\\parts" and "C:\\Proj" are the same folder
// there, and MSVC's lexically_relative calls them unrelated, so a path the user typed in
// another case was written absolute and lost its project_path.
inline std::filesystem::path relativeTo(const std::filesystem::path& target,
                                        const std::filesystem::path& base) {
    namespace fs = std::filesystem;
    const fs::path a = target.lexically_normal();
    const fs::path b = base.lexically_normal();
#if defined(_WIN32)
    auto same = [](const fs::path& x, const fs::path& y) {
        const auto& s = x.native();
        const auto& t = y.native();
        return s.size() == t.size() &&
               std::equal(s.begin(), s.end(), t.begin(), [](wchar_t c, wchar_t d) {
                   return std::towupper(c) == std::towupper(d);
               });
    };
    if (!same(a.root_name(), b.root_name()) || a.has_root_directory() != b.has_root_directory())
        return {};
    const fs::path ar = a.relative_path(), br = b.relative_path();
    auto ai = ar.begin(), bi = br.begin();
    while (ai != ar.end() && bi != br.end() && same(*ai, *bi)) { ++ai; ++bi; }
    if (ai == ar.end() && bi == br.end()) return ".";
    long n = 0;
    for (auto it = bi; it != br.end(); ++it) {
        if (*it == "..") --n;
        else if (!it->empty() && *it != ".") ++n;
    }
    if (n < 0) return {};
    if (n == 0 && ai == ar.end()) return ".";
    fs::path out;
    for (long i = 0; i < n; ++i) out /= "..";
    for (; ai != ar.end(); ++ai) out /= *ai;
    return out;
#else
    return a.lexically_relative(b);
#endif
}
}  // namespace portable_ref_detail

// Step 4 above, on its own: the file a reference names after its project was moved or
// copied (another machine, another OS, another user's folders).
inline std::filesystem::path relocateComponentRef(const std::string& stored,
                                                  const std::filesystem::path& baseDir) {
    namespace fs = std::filesystem;
    if (baseDir.empty()) return {};
    StoredRef ref = parseStoredRef(stored);
    if (ref.kind == StoredRef::Kind::DriveRelative) return {};
    // "../parts/a.step+": the climbing steps say where the file was, not what it is.
    std::vector<std::string> parts;
    for (const auto& p : ref.parts) if (p != "..") parts.push_back(p);
    if (parts.empty()) return {};
    constexpr int kMaxAncestors = 8;
    fs::path dir = baseDir.lexically_normal();
    for (int level = 0; level < kMaxAncestors && !dir.empty(); ++level) {
        const std::size_t shortest = level == 0 ? 1 : 2;
        for (std::size_t n = parts.size(); n >= shortest; --n) {
            const auto found = portable_ref_detail::joinIgnoringCase(dir, parts, parts.size() - n);
            if (!found.empty() && portable_ref_detail::isFile(found)) return found;
        }
        const fs::path parent = dir.parent_path();
        if (parent == dir) break;
        dir = parent;
    }
    return {};
}

struct ResolvedRef {
    std::filesystem::path path;  // the existing file, or the stored path as read here
                                 // (empty for a refused network path)
    bool found = false;
    const char* how = "missing";  // "exact", "case", "project", "moved", "missing" or "network"
};

// Steps 1-4 above. `projectRel` is the target's project-relative spelling, if the document
// stored one, and `projectRoot` the project folder it is relative to.
inline ResolvedRef resolveStoredRef(const std::string& stored, const std::filesystem::path& base,
                                    const std::string& projectRel = {},
                                    const std::filesystem::path& projectRoot = {}) {
    namespace fs = std::filesystem;
    ResolvedRef out;
    const StoredRef ref = parseStoredRef(stored);
    if (ref.kind == StoredRef::Kind::DriveRelative) return out;
    if (networkRefRefused(stored, base)) out.how = "network";
    else out.path = storedRefHere(ref, base);
    if (!out.path.empty() && portable_ref_detail::isFile(out.path)) {
        out.found = true;
        out.how = "exact";
        return out;
    }
    if (!out.path.empty()) {
        // Re-walk from the deepest folder that exists, so "Parts/A.step+" finds parts/a.step+.
        fs::path start = ref.kind == StoredRef::Kind::Relative ? base : out.path.root_path();
        auto steps = ref.parts;
        if (const auto hit = portable_ref_detail::joinIgnoringCase(start, steps);
            !hit.empty() && portable_ref_detail::isFile(hit)) {
            out.path = hit;
            out.found = true;
            out.how = "case";
            return out;
        }
    }
    if (!projectRel.empty() && !projectRoot.empty()) {
        const StoredRef rel = parseStoredRef(projectRel);
        if (rel.kind == StoredRef::Kind::Relative &&
            std::find(rel.parts.begin(), rel.parts.end(), "..") == rel.parts.end()) {
            if (const auto hit = portable_ref_detail::joinIgnoringCase(projectRoot, rel.parts);
                !hit.empty() && portable_ref_detail::isFile(hit)) {
                out.path = hit;
                out.found = true;
                out.how = "project";
                return out;
            }
        }
    }
    if (const auto moved = relocateComponentRef(stored, base); !moved.empty()) {
        out.path = moved;
        out.found = true;
        out.how = "moved";
    }
    return out;
}

// The '/'-separated UTF-8 spelling of a path.
inline std::string genericUtf8(const std::filesystem::path& p) {
#if defined(__cpp_char8_t)
    const auto text = p.generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
#else
    return p.generic_u8string();
#endif
}

// The UTF-8 spelling of a path with this OS's separators.
inline std::string nativeUtf8(const std::filesystem::path& p) {
#if defined(__cpp_char8_t)
    const auto text = p.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
#else
    return p.u8string();
#endif
}

// How a document in `base` should store a reference to `target` (both absolute). Relative
// when they share a folder below the filesystem root (or the drive), else absolute; always
// with '/' separators.
inline std::string portableRef(const std::filesystem::path& target, const std::filesystem::path& base) {
    const auto abs_target = target.lexically_normal();
    const auto dest = base.lexically_normal();
    const auto relative = portable_ref_detail::relativeTo(abs_target, dest);
    std::size_t up = 0, depth = 0;
    for (const auto& part : relative) if (part == "..") ++up;
    for (const auto& part : dest.relative_path()) if (!part.empty()) ++depth;
    const auto first = relative.begin();
    if (!relative.empty() && first != relative.end() && *first != "." && up < depth)
        return genericUtf8(relative);
    return genericUtf8(abs_target);
}

// `target` relative to `root`, '/'-separated, or empty when it is not inside `root`.
inline std::string projectRef(const std::filesystem::path& target, const std::filesystem::path& root) {
    if (root.empty()) return {};
    const auto relative = portable_ref_detail::relativeTo(target, root);
    if (relative.empty()) return {};
    for (const auto& part : relative) if (part == ".." || part == ".") return {};
    return genericUtf8(relative);
}

// The nearest folder at or above `dir` that is a project (holds .plm/manifest.json).
inline std::filesystem::path findProjectRoot(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    fs::path at = dir.lexically_normal();
    for (int level = 0; level < 32 && !at.empty(); ++level) {
        std::error_code ec;
        if (fs::is_regular_file(at / ".plm" / "manifest.json", ec)) return at;
        const fs::path parent = at.parent_path();
        if (parent == at) break;
        at = parent;
    }
    return {};
}

// The project folder of a document in `base`: the nearest PLM project at or above `base`,
// else the folder its stored climb names ("../..", or "." for `base` itself). The marker
// comes first because a climb is stale once the document moves within its project.
inline std::filesystem::path projectRootFor(const std::string* climb,
                                            const std::filesystem::path& base) {
    if (base.empty()) return {};
    if (auto marked = findProjectRoot(base); !marked.empty()) return marked;
    if (climb) {
        const StoredRef up = parseStoredRef(*climb);
        const bool only_up = std::all_of(up.parts.begin(), up.parts.end(),
                                         [](const std::string& p) { return p == ".."; });
        if (up.kind == StoredRef::Kind::Empty) return base.lexically_normal();
        if (up.kind == StoredRef::Kind::Relative && only_up) {
            auto root = base.lexically_normal();
            for (std::size_t i = 0; i < up.parts.size(); ++i) root = root.parent_path();
            return root;
        }
    }
    return {};
}

// The climb from `base` up to `root` ("../..", or "." for the same folder); empty when
// `base` is not inside `root`.
inline std::string projectClimb(const std::filesystem::path& base, const std::filesystem::path& root) {
    if (root.empty()) return {};
    const auto down = portable_ref_detail::relativeTo(base, root);
    if (down.empty()) return {};
    std::string climb;
    for (const auto& part : down) {
        if (part == "." ) continue;
        if (part == "..") return {};
        climb += climb.empty() ? ".." : "/..";
    }
    return climb.empty() ? "." : climb;
}

}  // namespace chudware::util
