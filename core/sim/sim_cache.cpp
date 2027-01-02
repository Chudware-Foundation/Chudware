// sim_cache.cpp — see sim_cache.h.
#include "sim/sim_cache.h"
#include "sim/result_version.h"

#include "doc/native_policy.h"
#include "util/resource_governor.h"
#include "util/sha256.h"

#include <atomic>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <list>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

#if !defined(_WIN32)
#  include <cerrno>
#  include <csignal>
#  include <unistd.h>
#else
#  include <process.h>
#  define NOMINMAX
#  include <windows.h>
#endif
namespace chudware::sim::cache {

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr const char* kBlobMagic = "AICRES1";
// /3: FEA results gained mesh_quality, reactions, provenance and vtu_path. A /2
// entry (memory, sidecar, or .step+ studies/<id>/results.npz) predates them, so
// serving it would hand back a result with no evidence packet.
// /4: static results gained the summary reduction disclosure — summary.
// max_von_mises_reduction / max_von_mises_raw_mpa / min_fos_raw / the masked-key
// lists, and the per-node summary_node array that the .vtu now carries. A /3
// entry reports a fixture-ring-masked peak as if it were the field's peak, and
// its cached vtu_path names a file written without the mask, so serving one
// would re-introduce exactly the 3.7x contradiction the disclosure closes.
// /5: measured-octave mesh admission replaces bbox-only coarsening, and closed_fit
// is an explicit contact idealization. A /4 entry can carry a different delivered
// mesh or omit these load-bearing modes; never reuse it as current evidence.
// /6: ladder probe anchors, local CAD size fields (without global curvature or
// explicit-size bbox coarsening), and measured edge/size-band/underresolved-wall
// evidence are part of the result; a /5 packet cannot certify this discretization.
// /7: the LEB-region quality pass runs to convergence (no 5-pass cap) over canonically
// ordered boundary faces, so refined regions mesh differently; a /6 entry is another mesh.
// /8: planar loads respect trimmed boundaries, curved tets require a full
// Jacobian bound and flat circular plates retain their rims. A /7 hit can
// restore a different loaded area or a folded mesh without a fresh solve.
// /9: swept through-bores and adaptive rim refinement change peak stresses
// and the node layout. Solve again before returning a current result.
// /10: curved tet10 pressure follows the local volume map. Recompute loads
// that could have been reversed by the old corner-centroid orientation.
// /11: sampled short cylinders could lose most of the loaded area.
// /12: remesh rectangular plates with several mounting holes.
// /13: thin orthogonal walls now keep their loaded and cooled face areas.
// /14: contact passes on moments, a clearance stays open unless closed_fit is asked for, and a
// contact-held body that can slide is refused.
// /15: a tilted part is meshed in its own orientation. Its old mesh had dents along the edges.
// /16: contact and bonded support end at a body edge, and a body that tips over is refused.
// /17: headline values on loose mesh elements are marked, and a part that moves more than its own
// size has no safety factor.
// /19: contact settles by the size of the wrong pushes, free motion is left out of the movement, and
// linear elements give no safety factor. 18 was never released.
// /20: airflow results carry the error of lift and side force.
// /21: the mesh keeps the corners, straight edges and bore rims of the part.
// /22: a step far lower than an element is left out of the mesh.
// /23: contact studies carry bolts and welds, and a fixture beside a contact holds only its own body.
// /24: a peak stress at a sharp inner corner is marked.
// /25: a fatigue study checks the first cycle for yielding.
// /26: contact.friction is solved. An older result for such a study ignored it.
// /27: a small size at a contact holds inside the part, small holes keep a round wall, and bodies that
// touch along a line are meshed each on its own.
// /28: the peak stress and safety factor count the stress at fixed faces.
// /29: each material yields at its own strength, and a part that yields says what stays deformed.
// /30: rollers and symmetry planes hold in studies with resting parts, which left them out before.
// /31: touching faces press on each other at points inside the faces and not node on node.
// /32: frequencies state how much too high they read because of the mesh.
// /33: resting parts settle under light loads that were refused, and touching areas can differ slightly.
// /34: a free spin or swing is taken out of the movement about the right axis when few points touch.
// /35: parts that touch at few points give their movement, which was refused.
// /36: a fatigue study with contact or bolts solves both ends of the load cycle, and a mean stress counts where it pulls.
// /37: glued faces follow each other over their whole area, not from node to node.
// /38: parts with fillets that fade out or with rounded pipe joints keep their edges.
// /39: touching faces press on each other over the pieces they share, and gaps are read along the push.
// /40: a study that can yield gives the load at which the part collapses.
// /41: a fatigue study with contact also counts the loads between the ends of its cycle.
// /42: a static study with contact says when the stress was higher before the full load.
// /43: values beside a sharp edge that a part presses on are marked, with the value elsewhere.
// /44: values where a bolt squeezes the part are marked, with the value without that squeeze.
// /45: a static study says how far the mesh can throw its peak stress off.
// /46: a fatigue life at a fixed face comes from the stress read there, not from the field at the clamp.
// /48: the bore of a boss that touches the edge of its plate stays open.
// /49: the collapse load is found again on finer elements where the metal flows.
// /50: no warning about the contact pressure beside a weld.
// /51: no temperature over time leaves the range that the start and the surroundings allow, and quadratic elements
// store heat consistently. Time steps follow short heat pulses.
// /52: a frequency study counts the loads and the weight that the part carries.
// /54: a material without a yield strength gives no safety factor.
// /56: a hole whose rim the part file lists twice is meshed as a hole.
// /61: a study short of memory gives an answer on fine meshes of linear elements with contact.
// /62: the stress of the loads that a shaken part carries counts in its safety factors.
// /63: the highest stress of a part counts where it lies beside a fixed face but not on it.
// /64: a static study turns a temperature into stress; before, it left a temperature out.
// /75: the steady pull at a clamp takes its full share of the endurance limit there while the part shakes.
// /76: the acceleration of a shaken part counts the modes that were not solved.
// /87: the stress in a butt weld counts bending through the plate.
// /88: a declared bond between bodies that do not meet is refused, and such a contact pair gets a warning.
// /89: a joint that opens at one bolt fails, and overlapping parts and coarse contact beside welds get a warning.
// /90: gaps that the mesh filled are also found with a local element size and in adaptive studies.
// /91: heat over few time steps says how far its temperatures can be off.
// /92: safety factors follow the yield strength of the yielding law, and yielding that the mesh misses is said.
// /93: a wind tunnel run waits for vortices to grow to full strength before it averages the forces.
// /94: frequency and vibration studies follow welds, and a bolted joint gives the range of its frequencies.
// /95: bolts bend and twist, and their bending counts in what they carry and in how they tire.
// /96: the stress of a shaken part counts what tightening its bolts puts on it.
// /97: a sine says how long a part lasts, at its worst frequency and in sweeps.
// /98: a shaken part says how long it lasts under all shaking together.
// /99: and so does the thread of each bolt.
// Does the change move a published number? Then see kResultVersion in result_version.h too: it marks
// results saved in documents, which this cache never sees.
// /100: a study shakes a part along several axes, and says once what the mesh does to the peak.
// /101: a shaken joint no longer says that repeated loads are not checked.
// /102: an attached mass, or a load off its face, is tied to nodes that are spread evenly over the face.
// /103: a core or ply is also judged by the stress along all its directions together.
// /104: the thin facings of a sandwich panel are judged against wrinkling.
// /105: a thin sheet glued to a thicker body is meshed for the stack, not for itself.
// /106: large thin sheets get elements wider than they are thick.
// /107: large box-shaped thin parts get the same mesh however much memory is free.
// /108: the stress at a clamp follows the curve of the bending.
// /109: the forces of the clamp give the stress at its edge.
// /110: a bolt near a clamp no longer raises the stress read at the clamp.
// /111: finer elements under the heads and nuts of bolts.
// /112: and around the hole where bolted parts meet.
// /113: and with up to about four bolts there. Contact pressure at the rim of a face without the average's bias.
// /115: contact pressure from a curved fit, smaller elements around bolt holes in static studies.
// /116: frequencies of large models without a factor of the stiffness, on finer meshes than memory allowed before.
// /123: buckling studies say what a real part carries.
// /114: contact pressure at a rim from a wider slope, and its stated loss from how steeply it rises.
// /117: smaller elements beside sharp inner corners for frequencies and buckling; box-shaped thin parts keep two layers in each wall.
// /118: smaller elements beside sharp inner corners in static studies too.
// /119: smaller elements around the holes for nine to seventeen bolts too.
// /120: accelerometers read at their own place instead of at the nearest node.
// /126: a plain tube with a wall thinner than half an element is swept with one row of elements through its wall.
// /127: smaller elements beside sharp inner corners stand on the surface of the part, not on its display triangles.
// /128: the design load of a buckling study also counts metal that yields beside the shapes that were found.
// /129: the yield and design loads of a buckling study count bending that grows faster than the load.
// /130: a static study also finds the load at which the part buckles, and gives no safety factor above it.
// /131: thin curved walls of any outline get one row of elements, and crowded buckling shapes are found from just below the lowest one.
// /132: loads and supports stay on their own side of a thin wall and cover all of a large curved face.
// /133: a static study says how far a part that leaves the linear theory really moves.
// /134: studies with contact or bolts also find the load at which the parts buckle.
// /135: a bolted study counts the pull of a cover that stretches, and a contact study takes up to 100 steps.
// /136: studies with yielding metal also find the load at which the part buckles.
// /137: in bolted studies an edge that the load bends a part over is found beside the push of the bolts, and the mesh error of a stress at a
// fixed face comes from the nodes it was read from.
// /138: parts that touch only once a gap closes are also checked for buckling as they stand before that.
// /139: a flat wall with one quadratic element through it is no longer called underresolved.
// /140: buckling is checked with solved friction too, and no small spring of the solve props up parts that can slide.
// /141: a life is withheld where the other end of the load cycle buckles the part.
// /142: with solved friction too, the faces of a bolted cover have to hold the pull of its sag, and studies with yielding
// look for that pull.
// /143: heated static studies look for the pull of a sheet that stretches.
// /144: contact studies without bolts look for it too.
// /145: frequencies under a load that stretches the part are those of the stretched part.
// /146: the pull of a sheet counts where a small gap closes too, and the buckling search stops sooner above 30.
// /147: the pull of a bolted cover counts where the bolts close a gap below it.
// /148: the pull of a sheet counts where the load brings it to rest on a stop.
// /149: a part that moves far has its real stress, and the whole balance gives how far.
// /150: that also with heat and near buckling.
// /151: bolts of a part that is pressed and bends further.
// /152: vibration about a position far off, with its real stress and pull.
// /153: a life from the real stress of a part that moves far.
// /154: heated sheets that come to rest on a stop, and parts that only friction holds as they bend.
constexpr const char* kCacheSchema = "chudware-simcache/154";
constexpr size_t kMemCapEntries = 64;
constexpr size_t kMaxSidecarOverhead = 4096;

// SHA-256 keeps content-address keys and corruption checks collision-resistant.
// The shared streaming implementation avoids copying large mesh/result payloads.
using util::sha256_hex;

bool all_finite(const json& v) {
    if (v.is_number_float()) return std::isfinite(v.get<double>());
    if (v.is_array() || v.is_object()) {
        for (auto it = v.begin(); it != v.end(); ++it)
            if (!all_finite(it.value())) return false;
    }
    return true;
}

// nlohmann::json uses an ordered object map, so dump() is canonical for this
// JSON type. Do not round: even a one-ULP physics-input change must miss.
std::string canonical_dump(const json& v) {
    if (!all_finite(v)) return {};
    return v.dump();
}

std::string kind_tag(Kind k) {
    switch (k) {
        case Kind::FeaStatic: return "fea_static";
        case Kind::FeaModal: return "fea_modal";
        case Kind::FeaThermal: return "fea_thermal";
        case Kind::Spice: return "spice";
        case Kind::Cfd: return "cfd";
        case Kind::Em: return "em";
    }
    return "unknown";
}

// ── In-process store ────────────────────────────────────────────────────────
struct Entry {
    json result;
};
struct MemStore {
    std::mutex mtx;
    std::unordered_map<std::string, Entry> map;
    std::list<std::string> lru;  // most-recent front
    Stats stats;
    std::string sidecar;
    fs::path cleaned_base;  // temp folder already cleared of ended processes' results
};
MemStore& store_state() {
    static MemStore s;
    return s;
}

void touch_lru(MemStore& s, const std::string& key) {
    s.lru.remove(key);
    s.lru.push_front(key);
    while (s.lru.size() > kMemCapEntries) {
        s.map.erase(s.lru.back());
        s.lru.pop_back();
    }
}

bool low_mem() { return chudware::governor::low_memory_now(); }

std::string memory_key(Kind kind, const std::string& input_hash) {
    return kind_tag(kind) + ":" + input_hash;
}

bool valid_sidecar_hash(const std::string& input_hash) {
    if (input_hash.size() < 16 || input_hash.size() > 128) return false;
    for (char c : input_hash)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

std::mutex& sidecar_io_mutex() {
    static std::mutex m;
    return m;
}

std::atomic<unsigned long long>& sidecar_tmp_sequence() {
    static std::atomic<unsigned long long> seq{0};
    return seq;
}

long long process_id() {
#if defined(_WIN32)
    return static_cast<long long>(_getpid());
#else
    return static_cast<long long>(getpid());
#endif
}

constexpr const char* kProcessDirPrefix = "chudware-sim-cache-";

bool process_ended(long long pid) {
#if defined(_WIN32)
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!process) return GetLastError() == ERROR_INVALID_PARAMETER;
    const bool ended = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    CloseHandle(process);
    return ended;
#else
    return ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH;
#endif
}

// Nothing reads a process's own folder after it ends, so the next process to store a result
// deletes it. Left alone they pile up in the user's temp folder for good.
void remove_ended_process_dirs(const fs::path& base) {
    std::error_code ec;
    const std::string prefix = kProcessDirPrefix;
    for (fs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = doc::native_policy::path_utf8(it->path().filename());
        if (name.rfind(prefix, 0) != 0) continue;
        const std::string pid = name.substr(prefix.size());
        if (pid.empty() || pid.size() > 9 || pid.find_first_not_of("0123456789") != std::string::npos)
            continue;
        std::error_code entry_ec;
        if (!fs::is_directory(it->symlink_status(entry_ec)) || !process_ended(std::stoll(pid)))
            continue;
        fs::remove_all(it->path(), entry_ec);
    }
}

std::string default_sidecar_dir() {
    auto directory = [](const char* name) -> fs::path {
#ifdef _WIN32
        const std::wstring wide(name, name + std::strlen(name));
        const wchar_t* value = _wgetenv(wide.c_str());
#else
        const char* value = std::getenv(name);
#endif
        return value && *value ? fs::path(value) : fs::path();
    };
    const fs::path configured = directory("CHUDWARE_SIM_CACHE_DIR");
    if (!configured.empty()) return doc::native_policy::path_utf8(configured);
    fs::path base = directory("TMPDIR");
    if (base.empty()) base = directory("TEMP");
    if (base.empty()) base = "/tmp";
    return doc::native_policy::path_utf8(
        base / (kProcessDirPrefix + std::to_string(process_id())));
}

// STEP content fingerprint. Failure returns empty so callers disable cache reuse
// instead of trusting a path that can later name different geometry.
std::string step_content_fingerprint(const std::string& path) {
    std::ifstream f(fs::u8path(path), std::ios::binary);
    if (!f) return {};
    util::Sha256 sha;
    std::array<char, 64 * 1024> buf{};
    while (f) {
        f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = f.gcount();
        if (got > 0)
            sha.update(reinterpret_cast<const uint8_t*>(buf.data()),
                       static_cast<size_t>(got));
    }
    if (!f.eof()) return {};
    return std::string("sha256:") + sha.finish_hex();
}

fs::path sidecar_file(const std::string& dir, Kind kind, const std::string& input_hash) {
    return fs::u8path(dir) / (kind_tag(kind) + "_" + input_hash + ".json");
}

bool atomic_replace(const fs::path& from, const fs::path& to) {
#if defined(_WIN32)
    return MoveFileExW(from.c_str(), to.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return ::rename(from.c_str(), to.c_str()) == 0;
#endif
}

bool write_sidecar(const std::string& dir, Kind kind, const std::string& input_hash,
                   const json& result, const std::string& body) {
    if (dir.empty() || !valid_sidecar_hash(input_hash) || !all_finite(result)) return false;
    json envelope = {{"engine", sim_cache_engine_key()},
                     {"kind", kind_tag(kind)},
                     {"input_hash", input_hash},
                     {"solved", true},
                     {"body_bytes", body.size()},
                     {"body_checksum", sha256_hex(body)},
                     {"result", result}};
    const std::string bytes = envelope.dump();
    if (bytes.size() > kMaxStudyResultBytes + kMaxSidecarOverhead) return false;

    std::lock_guard<std::mutex> io_lock(sidecar_io_mutex());
    std::error_code ec;
    fs::create_directories(fs::u8path(dir), ec);
    if (ec) return false;
    const fs::path p = sidecar_file(dir, kind, input_hash);
    const unsigned long long seq = sidecar_tmp_sequence().fetch_add(1);
    fs::path tmp = p;
    tmp += ".tmp." + std::to_string(process_id()) + "." + std::to_string(seq);
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out) {
            out.close();
            fs::remove(tmp, ec);
            return false;
        }
    }
    if (!atomic_replace(tmp, p)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

enum class SidecarRead { Missing, Hit, Corrupt, Stale };

SidecarRead read_sidecar(const std::string& dir, Kind kind, const std::string& input_hash,
                         json& result_out) {
    if (dir.empty() || !valid_sidecar_hash(input_hash)) return SidecarRead::Missing;
    std::lock_guard<std::mutex> io_lock(sidecar_io_mutex());
    const fs::path p = sidecar_file(dir, kind, input_hash);
    std::error_code ec;
    const auto size = fs::file_size(p, ec);
    if (ec) {
        std::error_code exists_ec;
        const bool exists = fs::exists(p, exists_ec);
        if (exists_ec) return SidecarRead::Corrupt;
        return exists ? SidecarRead::Corrupt : SidecarRead::Missing;
    }
    if (size > kMaxStudyResultBytes + kMaxSidecarOverhead) return SidecarRead::Corrupt;
    std::ifstream in(p, std::ios::binary);
    if (!in) return SidecarRead::Corrupt;
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (bytes.size() != size) return SidecarRead::Corrupt;
    try {
        const json env = json::parse(bytes);
        if (!env.is_object()) return SidecarRead::Corrupt;
        if (env.value("engine", std::string()) != sim_cache_engine_key())
            return SidecarRead::Stale;
        if (!env.value("solved", false) ||
            env.value("input_hash", std::string()) != input_hash ||
            env.value("kind", std::string()) != kind_tag(kind) ||
            !env.contains("result") || !env.contains("body_bytes") ||
            !env.contains("body_checksum"))
            return SidecarRead::Corrupt;
        const json& result = env["result"];
        if (!all_finite(result)) return SidecarRead::Corrupt;
        const std::string body = result.dump();
        if (!env["body_bytes"].is_number_unsigned() ||
            env["body_bytes"].get<size_t>() != body.size() ||
            !env["body_checksum"].is_string() ||
            env["body_checksum"].get<std::string>() != sha256_hex(body))
            return SidecarRead::Corrupt;
        result_out = result;
        return SidecarRead::Hit;
    } catch (...) {
        return SidecarRead::Corrupt;
    }
}

void put_u32_le(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xff));
    out.push_back(static_cast<char>((v >> 8) & 0xff));
    out.push_back(static_cast<char>((v >> 16) & 0xff));
    out.push_back(static_cast<char>((v >> 24) & 0xff));
}

uint32_t get_u32_le(const std::string& s, size_t pos) {
    if (pos + 4 > s.size()) return 0;
    return (uint32_t)(unsigned char)s[pos] |
           ((uint32_t)(unsigned char)s[pos + 1] << 8) |
           ((uint32_t)(unsigned char)s[pos + 2] << 16) |
           ((uint32_t)(unsigned char)s[pos + 3] << 24);
}

}  // namespace

const char* kind_name(Kind k) {
    switch (k) {
        case Kind::FeaStatic: return "fea_static";
        case Kind::FeaModal: return "fea_modal";
        case Kind::FeaThermal: return "fea_thermal";
        case Kind::Spice: return "spice";
        case Kind::Cfd: return "cfd";
        case Kind::Em: return "em";
    }
    return "unknown";
}

std::string sim_cache_engine_key() {
    return std::string(kCacheSchema) + ";results=" + std::to_string(kResultVersion);
}

std::string hash_inputs(Kind kind, const json& inputs) {
    if (kind_tag(kind) == "unknown") return {};
    try {
        const json envelope = {{"engine", sim_cache_engine_key()},
                               {"kind", kind_tag(kind)},
                               {"inputs", inputs}};
        const std::string canonical = canonical_dump(envelope);
        return canonical.empty() ? std::string() : sha256_hex(canonical);
    } catch (...) {
        return {};
    }
}

std::string hash_fea_study(Kind kind, const json& study) {
    if (kind != Kind::FeaStatic && kind != Kind::FeaModal && kind != Kind::FeaThermal)
        return {};
    if (!study.is_object()) return {};
    json s = study;
    if (kind == Kind::FeaStatic) {
        const char* selected = std::getenv("CHUDWARE_FEA_SOLVER");
        const std::string backend = selected ? selected : "";
        s["_native_linear_solver"] = {{"requested_backend", backend}};
        if (backend == "iccg") {
            const char* limit = std::getenv("CHUDWARE_FEA_ICCG_MAX_ITERATIONS");
            s["_native_linear_solver"]["iteration_limit"] =
                limit && limit[0] ? limit : "10000";
        }
    }
    if (kind == Kind::FeaModal)
        if (const char* selected = std::getenv("CHUDWARE_MODAL_SOLVER")) s["_native_modal_solver"] = selected;
    if (s.contains("step_path")) {
        if (!s["step_path"].is_string()) return {};
        const std::string path = s["step_path"].get<std::string>();
        if (!path.empty()) {
            const std::string fingerprint = step_content_fingerprint(path);
            if (fingerprint.empty()) return {};
            s["step_content"] = fingerprint;
            s.erase("step_path");
        }
    }
    // Old transient results sampled the source only at step endpoints.
    // Invalidate those studies without discarding unrelated solver results.
    if (kind == Kind::FeaThermal && s.contains("transient"))
        s["_native_thermal_time_integration"] = "step-mean/1";
    // Older static pressure packets lack per-load area and resultant evidence.
    if (kind == Kind::FeaStatic && s.contains("loads") && s["loads"].is_array())
        for (const auto& load : s["loads"])
            if (load.is_object() && load.contains("type") && load["type"] == "pressure") {
                s["_pressure_area_revision"] = 1;
                break;
            }
    // Cache-control / progress side-channels do not affect solver physics.
    s.erase("progress_path");
    s.erase("_cache");
    // Old steady results can include unanchored components.
    if (kind == Kind::FeaThermal && !s.contains("transient"))
        s["_native_thermal_components"] = 1;
    return hash_inputs(kind, s);
}

std::string hash_spice(const json& circuit, const json& study) {
    json inputs = {{"circuit", circuit}, {"study", study}};
    return hash_inputs(Kind::Spice, inputs);
}

std::string hash_cfd(const json& geom_and_params) {
    return hash_inputs(Kind::Cfd, geom_and_params);
}

Lookup lookup(Kind kind, const std::string& input_hash) {
    Lookup L;
    L.input_hash = input_hash;
    auto& st = store_state();
    if (!valid_sidecar_hash(input_hash) || kind_tag(kind) == "unknown") {
        std::lock_guard<std::mutex> lk(st.mtx);
        ++st.stats.misses;
        return L;
    }
    if (low_mem()) {
        L.reason = "low_memory";
        std::lock_guard<std::mutex> lk(st.mtx);
        ++st.stats.misses;
        return L;
    }

    const std::string fallback_dir = default_sidecar_dir();
    const std::string key = memory_key(kind, input_hash);

    // Keep directory selection and the memory generation locked across disk
    // fallback. set_sidecar_dir therefore has a clear before/after ordering.
    std::lock_guard<std::mutex> lk(st.mtx);
    const std::string& dir = st.sidecar.empty() ? fallback_dir : st.sidecar;
    auto it = st.map.find(key);
    if (it != st.map.end()) {
        L.hit = true;
        L.result = it->second.result;
        L.reason = "hit";
        touch_lru(st, key);
        ++st.stats.hits;
        return L;
    }
    json side;
    SidecarRead disk = SidecarRead::Corrupt;
    try {
        disk = read_sidecar(dir, kind, input_hash, side);
    } catch (...) {
        disk = SidecarRead::Corrupt;
    }
    if (disk == SidecarRead::Hit) {
        st.map[key] = Entry{side};
        touch_lru(st, key);
        ++st.stats.hits;
        L.hit = true;
        L.result = std::move(side);
        L.reason = "hit";
        return L;
    }

    ++st.stats.misses;
    L.reason = disk == SidecarRead::Corrupt ? "corrupt"
             : disk == SidecarRead::Stale   ? "stale"
                                            : "miss";
    return L;
}

bool store(Kind kind, const std::string& input_hash, const json& result) {
    auto& st = store_state();
    if (!valid_sidecar_hash(input_hash) || kind_tag(kind) == "unknown" ||
        !all_finite(result)) {
        std::lock_guard<std::mutex> lk(st.mtx);
        ++st.stats.drops;
        return false;
    }
    if (low_mem()) {
        std::lock_guard<std::mutex> lk(st.mtx);
        ++st.stats.drops;
        return false;
    }
    std::string dumped;
    try {
        dumped = result.dump();
    } catch (...) {
        std::lock_guard<std::mutex> lk(st.mtx);
        ++st.stats.drops;
        return false;
    }
    if (dumped.size() > kMaxStudyResultBytes) {
        std::lock_guard<std::mutex> lk(st.mtx);
        ++st.stats.drops;
        return false;
    }
    const std::string fallback_dir = default_sidecar_dir();
    {
        // Directory selection, disk replacement and memory publication are one
        // serialized generation relative to lookup/store/set_sidecar_dir.
        std::lock_guard<std::mutex> lk(st.mtx);
        const std::string& dir = st.sidecar.empty() ? fallback_dir : st.sidecar;
        try {
            const fs::path folder = fs::u8path(dir);
            if (doc::native_policy::path_utf8(folder.filename()) ==
                    kProcessDirPrefix + std::to_string(process_id()) &&
                st.cleaned_base != folder.parent_path()) {
                st.cleaned_base = folder.parent_path();
                remove_ended_process_dirs(st.cleaned_base);
            }
            write_sidecar(dir, kind, input_hash, result, dumped);  // best-effort
        } catch (...) {
            // Memory publication remains valid; persistence is optional.
        }
        const std::string key = memory_key(kind, input_hash);
        st.map[key] = Entry{result};
        touch_lru(st, key);
        ++st.stats.stores;
    }
    return true;
}

void set_sidecar_dir(const std::string& dir) {
    auto& st = store_state();
    std::lock_guard<std::mutex> lk(st.mtx);
    st.sidecar = dir;
}

std::string sidecar_dir() {
    auto& st = store_state();
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (!st.sidecar.empty()) return st.sidecar;
    }
    return default_sidecar_dir();
}

void clear() {
    auto& st = store_state();
    std::lock_guard<std::mutex> lk(st.mtx);
    st.map.clear();
    st.lru.clear();
}

Stats stats() {
    auto& st = store_state();
    std::lock_guard<std::mutex> lk(st.mtx);
    return st.stats;
}

void reset_stats() {
    auto& st = store_state();
    std::lock_guard<std::mutex> lk(st.mtx);
    st.stats = Stats{};
}

std::string encode_result_blob(Kind kind, const std::string& input_hash, const json& result) {
    if (low_mem() || input_hash.empty() || kind_tag(kind) == "unknown" ||
        !all_finite(result))
        return {};
    try {
        const std::string body_s = result.dump();
        json header = {{"engine", sim_cache_engine_key()},
                       {"input_hash", input_hash},
                       {"kind", kind_tag(kind)},
                       {"solved", true},
                       {"body_bytes", body_s.size()},
                       {"body_checksum", sha256_hex(body_s)}};
        const std::string header_s = header.dump();
        if (header_s.empty() ||
            header_s.size() + body_s.size() + 8 + 4 > kMaxStudyResultBytes ||
            header_s.size() > std::numeric_limits<uint32_t>::max())
            return {};
        std::string out;
        out.reserve(8 + 4 + header_s.size() + body_s.size());
        out.append(kBlobMagic, 8);
        put_u32_le(out, static_cast<uint32_t>(header_s.size()));
        out.append(header_s);
        out.append(body_s);
        return out;
    } catch (...) {
        return {};
    }
}

bool decode_result_blob(const std::string& blob, Kind& kind_out, std::string& input_hash_out,
                        json& result_out) {
    if (blob.size() < 12 || blob.size() > kMaxStudyResultBytes) return false;
    if (blob.compare(0, 8, kBlobMagic, 8) != 0) return false;
    const uint32_t hlen = get_u32_le(blob, 8);
    if (hlen == 0 || static_cast<size_t>(hlen) > blob.size() - 12) return false;
    try {
        const json header = json::parse(blob.substr(12, hlen));
        if (!header.is_object() ||
            header.value("engine", std::string()) != sim_cache_engine_key() ||
            !header.value("solved", false) ||
            !header.contains("input_hash") || !header["input_hash"].is_string() ||
            header["input_hash"].get<std::string>().empty() ||
            !header.contains("body_bytes") || !header["body_bytes"].is_number_unsigned() ||
            !header.contains("body_checksum") || !header["body_checksum"].is_string())
            return false;

        Kind decoded_kind;
        const std::string k = header.value("kind", std::string());
        if (k == "fea_static") decoded_kind = Kind::FeaStatic;
        else if (k == "fea_modal") decoded_kind = Kind::FeaModal;
        else if (k == "fea_thermal") decoded_kind = Kind::FeaThermal;
        else if (k == "spice") decoded_kind = Kind::Spice;
        else if (k == "cfd") decoded_kind = Kind::Cfd;
        else if (k == "em") decoded_kind = Kind::Em;
        else return false;

        const std::string body = blob.substr(12 + hlen);
        if (header["body_bytes"].get<size_t>() != body.size() ||
            header["body_checksum"].get<std::string>() != sha256_hex(body))
            return false;
        json decoded_result = json::parse(body);
        if (!all_finite(decoded_result)) return false;

        kind_out = decoded_kind;
        input_hash_out = header["input_hash"].get<std::string>();
        result_out = std::move(decoded_result);
        return true;
    } catch (...) {
        return false;
    }
}

std::string study_result_entry(const std::string& study_id) {
    return "studies/" + study_id + "/results.npz";
}

void erase_study_results(std::map<std::string, std::string>& extra) {
    for (auto it = extra.begin(); it != extra.end();) {
        const std::string& n = it->first;
        // studies/<id>/results.npz  or  studies/<id>/results.*
        if (n.rfind("studies/", 0) == 0 && n.find("/results.") != std::string::npos)
            it = extra.erase(it);
        else
            ++it;
    }
}

bool put_study_result(std::map<std::string, std::string>& extra, const std::string& study_id,
                      Kind kind, const std::string& input_hash, const json& result) {
    if (study_id.empty()) return false;
    const std::string key = study_result_entry(study_id);
    extra.erase(key);  // erase-first
    std::string blob = encode_result_blob(kind, input_hash, result);
    if (blob.empty()) return false;
    extra[key] = std::move(blob);
    return true;
}

bool get_study_result(const std::map<std::string, std::string>& extra,
                      const std::string& study_id, Kind& kind_out, std::string& input_hash_out,
                      json& result_out) {
    auto it = extra.find(study_result_entry(study_id));
    if (it == extra.end()) return false;
    return decode_result_blob(it->second, kind_out, input_hash_out, result_out);
}

}  // namespace chudware::sim::cache
