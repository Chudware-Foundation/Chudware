// core/cam/session.cpp — the stateful CAM job document session + the cam_* RPC
// entry points the libchudware C ABI dispatches to. Mirrors chudware::ecad::session:
// a global store keyed by doc_id, a revision counter, bounded JSON-snapshot
// undo/redo, and an OpError-enveloped ops vocabulary.
#include "cam/session.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <utility>
#include <mutex>
#include <set>
#include <unordered_map>

#include "cam/feeds.h"
#include "cam/library.h"
#include "cam/model.h"
#include "cam/operations.h"
#include "cam/post.h"
#include "cam/sheet_metal.h"
#include "cam/stock_sim.h"
#include "cam/audit.h"
#include "cam/cut/nest.h"
#include "cam/heightfield.h"
#include "doc/byte_budget.h"
#include "util/platform_paths.h"
#include "util/portable_ref.h"
#include "miniz.h"

namespace chudware {
namespace cam {

namespace {

// Match the native editable-container payload budgets. miniz reads its central
// directory during init, so its metadata allocator must enforce admission too.
constexpr mz_uint kMaxArchiveEntries = 4096;
constexpr mz_uint64 kMaxArchiveBytes = 256ull * 1024ull * 1024ull;
constexpr std::size_t kMaxDirectoryBytes = 8 * 1024 * 1024;
constexpr mz_uint64 kMaxEntryBytes = 64ull * 1024ull * 1024ull;
constexpr mz_uint64 kMaxInflatedBytes = 256ull * 1024ull * 1024ull;
constexpr mz_uint64 kMaxCompressionRatio = 200;
// What cam_open admits of a job.json, and cam_save therefore writes. Each 3D operation holds its
// own mesh as text (13 MB for a plate with 1,600 holes), so the job may fill the whole archive.
constexpr mz_uint64 kMaxJobBytes = kMaxInflatedBytes - 64 * 1024;  // the rest is for MANIFEST
constexpr int kMaxJobDepth = 128;
constexpr std::size_t kMaxJobValueBytes = 512u * 1024u * 1024u;  // as parsed values

struct ZipAllocationBudget {
    mz_zip_archive& zip;
    const char* refusal = nullptr;

    bool admit(std::size_t items, std::size_t size) {
        if (zip.m_total_files > kMaxArchiveEntries)
            refusal = "ZIP entry count limit exceeded";
        else if (size && items > kMaxDirectoryBytes / size)
            refusal = "ZIP central-directory byte limit exceeded";
        return refusal == nullptr;
    }
};

void* zip_alloc(void* opaque, std::size_t items, std::size_t size) {
    return static_cast<ZipAllocationBudget*>(opaque)->admit(items, size)
        ? miniz_def_alloc_func(nullptr, items, size) : nullptr;
}

void* zip_realloc(void* opaque, void* address, std::size_t items, std::size_t size) {
    return static_cast<ZipAllocationBudget*>(opaque)->admit(items, size)
        ? miniz_def_realloc_func(nullptr, address, items, size) : nullptr;
}

void zip_free(void*, void* address) {
    miniz_def_free_func(nullptr, address);
}

}  // namespace

std::string read_zip_member(const std::string& path, const std::string& member,
                            const std::string& what, std::uint64_t max_bytes) {
    // Pin the same opened file for size admission and extraction.
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(
#ifdef _WIN32
        _wfopen(std::filesystem::u8path(path).c_str(), L"rb"), &std::fclose);
#else
        std::fopen(path.c_str(), "rb"), &std::fclose);
#endif
    auto refuse = [&](const std::string& message) {
        throw OpError("io_error", what + ": " + message, json::object());
    };
    if (!file) refuse("cannot open archive: " + path);
    if (std::fseek(file.get(), 0, SEEK_END) != 0) refuse("cannot size archive");
    const long file_bytes = std::ftell(file.get());
    if (file_bytes < 0) refuse("cannot size archive");
    if (static_cast<mz_uint64>(file_bytes) > kMaxArchiveBytes)
        refuse("ZIP archive byte limit exceeded");
    if (std::fseek(file.get(), 0, SEEK_SET) != 0) refuse("cannot seek archive");

    mz_zip_archive zip{};
    ZipAllocationBudget budget{zip};
    zip.m_pAlloc = zip_alloc;
    zip.m_pRealloc = zip_realloc;
    zip.m_pFree = zip_free;
    zip.m_pAlloc_opaque = &budget;
    if (!mz_zip_reader_init_cfile(&zip, file.get(), static_cast<mz_uint64>(file_bytes),
                                   MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY))
        refuse(budget.refusal ? budget.refusal : "invalid ZIP archive");
    struct ReaderGuard {
        mz_zip_archive& zip;
        ~ReaderGuard() { mz_zip_reader_end(&zip); }
    } guard{zip};

    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    if (count > kMaxArchiveEntries) refuse("ZIP entry count limit exceeded");
    if (mz_zip_get_central_dir_size(&zip) > kMaxDirectoryBytes)
        refuse("ZIP central-directory byte limit exceeded");
    mz_uint64 declared_total = 0;
    std::set<std::string> names;
    mz_uint job_index = count;
    mz_uint64 job_bytes = 0;
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat st{};
        if (!mz_zip_reader_file_stat(&zip, i, &st)) refuse("invalid ZIP member metadata");
        if (st.m_uncomp_size > kMaxInflatedBytes - declared_total)
            refuse("ZIP aggregate byte limit exceeded");
        declared_total += st.m_uncomp_size;
        const mz_uint name_size = mz_zip_reader_get_filename(&zip, i, nullptr, 0);
        if (!name_size || name_size > 65536) refuse("invalid ZIP member name");
        std::string name(name_size, '\0');
        if (mz_zip_reader_get_filename(&zip, i, name.data(), name_size) != name_size)
            refuse("invalid ZIP member name");
        name.resize(name_size - 1);
        if (name.find('\0') != std::string::npos) refuse("invalid ZIP member name");
        if (name == member && !st.m_is_directory) {
            job_index = i;
            job_bytes = st.m_uncomp_size;
        }
        if (st.m_uncomp_size > (name == member ? max_bytes : kMaxEntryBytes))
            refuse("ZIP entry byte limit exceeded");
        // The compressed size is itself bounded by the admitted archive. Divide
        // with a remainder to avoid overflow and admit exactly the ratio ceiling.
        if (st.m_uncomp_size &&
            (!st.m_comp_size ||
             (st.m_uncomp_size - 1) / st.m_comp_size >= kMaxCompressionRatio))
            refuse("ZIP compression ratio limit exceeded");
        for (char& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (!names.insert(std::move(name)).second)
            refuse("duplicate or case-aliased ZIP member name");
    }
    if (job_index == count) refuse("no " + member + " in archive");
    // One admitted output buffer, indexed extraction, and miniz's actual stream
    // size/CRC checks. A dishonest expanded-size claim cannot grow this buffer.
    std::string data(static_cast<std::size_t>(job_bytes), '\0');
    if (!mz_zip_reader_extract_to_mem(&zip, job_index, data.data(), data.size(), 0))
        refuse("cannot inflate " + member);
    return data;
}

namespace {

constexpr std::size_t kUndoLimit = 50;

// A snapshot shares the geometry of its operations with the job and the other snapshots.
struct UndoEntry {
    Job job;
    std::vector<std::pair<const void*, std::size_t>> parts;  // that geometry, and about how large it is
};

struct CamSession {
    Job job;
    long revision = 1;
    bool dirty = true;
    std::string path;
    std::vector<UndoEntry> undo, redo;
    // cached generated toolpaths per setup id; invalidated on edit.
    std::unordered_map<std::string, std::vector<Toolpath>> cache;
    // Generation diagnostics must survive alongside cached paths, including refused ops.
    std::unordered_map<std::string, json> generation_warnings;
    // last simulate_setup remaining heightfield per setup id (rest stock / from_sim).
    std::unordered_map<std::string, HeightField> lastRemaining;
    bool stale = true;
};

std::mutex g_mtx;
std::unordered_map<std::string, CamSession> g_store;
long g_seq = 0;
thread_local bool g_locked_by_me = false;

std::string new_id(const char* prefix) {
    char b[48];
    std::snprintf(b, sizeof(b), "%s%ld", prefix, ++g_seq);
    return b;
}

CamSession& must(const std::string& doc_id) {
    auto it = g_store.find(doc_id);
    if (it == g_store.end())
        throw OpError("unknown_doc", "no such CAM document: " + doc_id, json{{"doc_id", doc_id}});
    return it->second;
}

void push_history(std::vector<UndoEntry>& stack, const Job& job) {
    UndoEntry entry{job, {}};
    std::unordered_map<const void*, std::size_t> sizes;
    if (!stack.empty()) sizes.insert(stack.back().parts.begin(), stack.back().parts.end());
    for (const Setup& su : entry.job.setups) {
        entry.parts.emplace_back(&*su.stock.solid, su.stock.solid->verts.size() * sizeof(Vec3) +
                                                       su.stock.solid->tris.size() * 3 * sizeof(int));
        for (const Operation& op : su.operations) {
            const auto known = sizes.find(&*op.geometry);
            entry.parts.emplace_back(&*op.geometry, known != sizes.end()
                                                        ? known->second
                                                        : chudware::doc::json_bytes(*op.geometry));
        }
    }
    stack.push_back(std::move(entry));
    // Keep the newest: at most kUndoLimit, and past kUndoMinSteps only what fits in kUndoStackBytes.
    std::size_t kept = 0, bytes = 0;
    std::set<const void*> counted;
    for (; kept < stack.size() && kept < kUndoLimit; ++kept) {
        for (const auto& [part, size] : stack[stack.size() - 1 - kept].parts)
            if (counted.insert(part).second) bytes += size;
        if (kept >= chudware::doc::kUndoMinSteps && bytes > chudware::doc::kUndoStackBytes) break;
    }
    stack.erase(stack.begin(), stack.end() - static_cast<std::ptrdiff_t>(kept));
}

void snapshot(CamSession& s) {
    push_history(s.undo, s.job);
    s.redo.clear();
}

// compact tree view for the GUI / agent
json tree_of(const Job& job) {
    json setups = json::array();
    for (auto& su : job.setups) {
        json ops = json::array();
        for (auto& o : su.operations) {
            json op{{"id", o.id}, {"name", o.name}, {"type", to_string(o.type)},
                    {"tool_number", o.tool_number}, {"suppressed", o.suppressed}};
            // Per-op frame + untyped overflow (datum/fixture notes live in
            // `extra`) — additive so setup sheets / work instructions can show
            // the real per-op WCS instead of assuming the setup's.
            if (o.wcs) op["wcs"] = o.wcs->to_json();
            if (!o.extra.empty()) op["extra"] = o.extra;
            // Every parameter for an editor; the geometry (a mesh can be megabytes) is counted.
            json detail = o.settings_json();
            json geometry = json::object();
            for (auto it = o.geometry->begin(); it != o.geometry->end(); ++it)
                geometry[it.key()] = it.key() == "mesh" && it->is_object()
                                         ? json(it->contains("tris") ? it->at("tris").size() / 3 : 0)
                                     : it->is_array() ? json(it->size()) : *it;
            detail["geometry"] = std::move(geometry);
            op["detail"] = std::move(detail);
            ops.push_back(std::move(op));
        }
        setups.push_back(json{{"id", su.id}, {"name", su.name},
                              {"machine", to_string(su.machine.kind)},
                              {"machine_detail", su.machine.to_json()},
                              {"stock", su.stock.to_json()}, {"wcs", su.wcs.to_json()},
                              {"workholding", su.workholding.to_json()},
                              {"operations", ops}});
    }
    json tools = json::array();
    for (auto& t : job.tools.tools)
        tools.push_back(json{{"number", t.number}, {"name", t.name}, {"type", to_string(t.type)},
                             {"diameter", t.diameter},
                             {"holder_diameter", t.holder_diameter},
                             {"holder_length", t.holder_length},
                             {"tool_material", t.tool_material}, {"detail", t.to_json()}});
    return json{{"id", job.id}, {"name", job.name}, {"units", job.units}, {"post", job.post},
                {"part", job.part}, {"tools", tools}, {"setups", setups}};
}

Setup* find_setup(Job& job, const std::string& id) {
    for (auto& s : job.setups) if (s.id == id) return &s;
    return nullptr;
}
Setup& first_or(Job& job, const std::string& id) {
    if (!id.empty()) { Setup* s = find_setup(job, id); if (s) return *s; }
    if (job.setups.empty()) throw OpError("invalid_op", "no setups in job", json::object());
    return job.setups.front();
}

OpContext make_ctx(const Setup& su, const ToolLibrary& lib, int tool_number) {
    OpContext ctx;
    ctx.machine = su.machine;
    ctx.stock = su.stock;
    ctx.wcs = su.wcs;
    ctx.workholding = su.workholding;
    ctx.material_id = su.stock.material.empty() ? "aluminum" : su.stock.material;
    const Tool* t = lib.find(tool_number);
    if (t) ctx.tool = *t;
    else { ctx.tool.number = tool_number; }
    return ctx;
}

// generate (and cache) all toolpaths for one setup
std::vector<Toolpath> generate_setup(const Job& job, const Setup& su, json* warnings) {
    std::vector<Toolpath> out;
    for (const Operation& op : su.operations) {
        if (op.suppressed) continue;
        OpContext ctx = make_ctx(su, job.tools, op.tool_number);
        GenResult r = generate(op, ctx);
        if (!r.ok || r.path.moves.empty()) {
            if (warnings) warnings->push_back(json{{"op", op.id},
                                                   {"error", r.ok ? "no toolpath moves generated" : r.error}});
            continue;
        }
        for (auto& w : r.warnings) if (warnings) warnings->push_back(json{{"op", op.id}, {"warning", w}});
        out.push_back(std::move(r.path));
    }
    return out;
}

const std::vector<Toolpath>& ensure_setup(CamSession& s, const Setup& su) {
    auto it = s.cache.find(su.id);
    if (it == s.cache.end() || s.stale) {
        json warnings = json::array();
        s.cache[su.id] = generate_setup(s.job, su, &warnings);
        s.generation_warnings[su.id] = std::move(warnings);
    }
    return s.cache.at(su.id);
}

bool append_generation_warnings(json& warnings, const json& generated,
                                json* errors = nullptr) {
    bool incomplete = false;
    for (const auto& entry : generated) {
        if (entry.contains("error")) {
            std::string note = "operation " + entry.value("op", std::string()) +
                               ": " + entry["error"].get<std::string>();
            warnings.push_back(note);
            if (errors) errors->push_back(note);
            incomplete = true;
        } else if (entry.contains("warning")) {
            warnings.push_back("operation " + entry.value("op", std::string()) +
                               ": " + entry["warning"].get<std::string>());
        }
    }
    return incomplete;
}

// ── operation parameter schema ──
// Every field an operation accepts, so a misspelled or invented parameter is refused
// with the valid names instead of being dropped (a dropped `diameter` on bore2d, or
// `plunge_feed` for `plunge`, silently machined something else).
struct ParamDoc { const char* name; const char* type; const char* doc; };

const std::vector<ParamDoc>& common_params() {
    static const std::vector<ParamDoc> v = {
        {"id", "string", "operation id (assigned when omitted)"},
        {"name", "string", "display name"},
        {"type", "string", "operation type (see op_types)"},
        {"tool_number", "int", "tool library number"},
        {"suppressed", "bool", "skip this operation"},
        {"wcs", "object", "per-operation work coordinate system {origin, x_dir, z_dir, offset, offset_sub}"},
        {"heights", "object", "{clearance, retract, top, bottom}: absolute Z in part coordinates"},
        {"geometry", "object", "machined geometry: regions | contours | points | holes | profile | mesh | axes"},
        {"stepover", "mm", "radial step (0 = from feeds/tool)"},
        {"stepdown", "mm", "axial depth per pass (0 = one pass)"},
        {"stock_to_leave", "mm", "radial finishing allowance"},
        {"stock_to_leave_axial", "mm", "floor finishing allowance"},
        {"tolerance", "mm", "chord tolerance"},
        {"pattern", "string", "zigzag | oneway | spiral | concentric | morphed_spiral | radial"},
        {"direction", "string", "climb | conventional"},
        {"angle", "deg", "raster angle"},
        {"multi_depth", "bool", "step down in stepdown increments"},
        {"arc_blend_linking", "bool", "adaptive arc-blend ring linking"},
        {"lead_in", "object|string|number|false", "{type: arc|line|tangent|none, radius, length, angle, feed_scale}; \"none\", 0 or false = no lead, a number = arc radius"},
        {"lead_out", "object|string|number|false", "same forms as lead_in"},
        {"ramp", "object", "{type: helix|zigzag|plunge|profile, angle (deg), diameter (helix mm, clamped to fit), clearance}"},
        {"rpm", "rpm", "spindle speed (0 = from feeds)"},
        {"feed", "mm/min", "cutting feed (0 = from feeds)"},
        {"plunge", "mm/min", "Z plunge feed (0 = from feeds)"},
        {"lead_feed", "mm/min", "lead-in/out feed"},
        {"ramp_feed", "mm/min", "ramp/helix feed"},
        {"spindle_dir", "int", "1 = M3, -1 = M4"},
        {"coolant", "string", "off | flood | mist | air | through (posted only when the machine has it)"},
        {"surface_speed_mode", "string", "rpm | css (turning)"},
        {"comp_side", "string", "outside | inside | on (left/right = outside/inside). outside keeps the material: a region's outer boundary is cut outside it and its holes inside them"},
        {"comp_in_control", "bool", "controller compensation (path on the line)"},
        {"tab_count", "int", "holding tabs per loop on the last depth"},
        {"tab_height", "mm", "tab height above the final depth"},
        {"tab_width", "mm", "tab width along the loop"},
        {"finish_passes", "int", "spring passes at final depth"},
        {"roughing_passes_step", "mm", "radial roughing increment"},
        {"cycle", "string", "drill cycle: drill | peck | chipbreak | tap | rigidtap | ream | bore | spot | backbore; turning: canned (turn_rough G71/G70) | longhand (turn_thread G32/G33)"},
        {"peck", "mm", "peck increment"},
        {"dwell", "s", "dwell at depth"},
        {"break_chip", "mm", "chip-break retract"},
        {"tip_through", "mm", "break-through added to depth"},
        {"css", "m/min", "constant surface speed (turning)"},
        {"max_turn_rpm", "rpm", "CSS rpm clamp"},
        {"turn_clearance", "mm", "turning clearance off the profile"},
        {"infeed", "mm", "grooving/threading infeed per pass"},
        {"thread_pitch", "mm", "turning thread pitch"},
        {"thread_depth", "mm", "total thread depth"},
        {"thread_passes", "int", "threading passes (0 = auto)"},
        {"id_op", "bool", "internal (ID) turning"},
        {"back_turn", "bool", "turning: feed toward +Z, away from the chuck"},
        {"chamfer", "mm", "groove-top / part-off edge chamfer"},
        {"thread_starts", "int", "thread starts (lead = pitch * starts)"},
        {"thread_taper", "mm", "thread radius change from start to end (0 = straight)"},
        {"thread_angle", "deg", "thread form included angle (default 60)"},
        {"infeed_angle", "deg", "threading flank infeed angle (0 = radial)"},
        {"infeed_mode", "string", "threading infeed: constant_area | constant_depth"},
        {"slow_radius", "mm", "part-off: reduced feed inside this radius"},
        {"slow_feed_scale", "0..1", "part-off feed multiplier inside slow_radius"},
        {"passes", "int", "repeated 2D-head cut passes"},
        {"pierce_delay", "s", "2D-head pierce dwell"},
        {"pierce_height", "mm", "2D-head pierce standoff"},
        {"cut_height", "mm", "2D-head cut standoff"},
        {"kerf_override", "mm", "2D-head kerf override"},
        {"power", "0..1", "laser power / plasma amperage scale"},
        {"feed_rate", "mm/min", "2D-head cut feed"},
        {"extra", "object", "free-form notes and op-specific values (datum, fixture_notes, feed_mode)"},
    };
    return v;
}

// Op-specific parameters; given at the top level they are stored in `extra`.
const std::vector<ParamDoc>& specific_params(OpType t) {
    static const std::vector<ParamDoc> none;
    static const std::vector<ParamDoc> slot = {{"width", "mm", "slot width (default tool diameter; wider is pocketed)"}};
    static const std::vector<ParamDoc> engrave = {{"width", "mm", "engrave line width"},
                                                  {"vcarve", "0|1", "V-bit: carve geometry.regions along their medial axis, depth from the local width"}};
    static const std::vector<ParamDoc> chamfer = {{"width", "mm", "chamfer width"},
                                                  {"tip_offset", "mm", "tool tip offset from the edge"}};
    static const std::vector<ParamDoc> bore = {{"diameter", "mm", "finished bore diameter for geometry.points (geometry.holes[i].dia overrides per hole)"}};
    static const std::vector<ParamDoc> thread = {{"diameter", "mm", "thread major diameter"},
                                                 {"external", "0|1", "external thread"}};
    static const std::vector<ParamDoc> drill = {{"spot_depth", "mm", "spot drill depth"}};
    static const std::vector<ParamDoc> probe = {{"probe_dist", "mm", "lateral probe travel"}};
    static const std::vector<ParamDoc> part = {{"part_x", "mm", "parting position"}};
    static const std::vector<ParamDoc> wrap = {{"wrap_radius", "mm", "cylinder radius the contours are wrapped onto"}};
    static const std::vector<ParamDoc> rotary4 = {{"strategy", "string", "finish | rough"},
                                                  {"stock_radius", "mm", "roughing start radius (default from the stock)"}};
    static const std::vector<ParamDoc> multiaxis = {
        {"axis_mode", "string", "normal | toward_point | away_from_point | fixed"},
        {"lead_deg", "deg", "lead angle along the feed direction"},
        {"axis_point", "[x,y,z]", "point for toward_point / away_from_point"},
        {"axis", "[i,j,k]", "tool axis for fixed"},
        {"max_tilt_deg", "deg", "largest tilt from +Z"}};
    switch (t) {
        case OpType::Slot: return slot;
        case OpType::Engrave: case OpType::Trace: return engrave;
        case OpType::Chamfer2D: return chamfer;
        case OpType::Bore2D: return bore;
        case OpType::ThreadMill: return thread;
        case OpType::Drill: return drill;
        case OpType::Probe: return probe;
        case OpType::TurnPart: return part;
        case OpType::RotaryWrap: return wrap;
        case OpType::Rotary4: return rotary4;
        case OpType::MultiAxisFinish: return multiaxis;
        default: return none;
    }
}

const char* geometry_doc(OpType t) {
    switch (t) {
        case OpType::Face: return "regions (optional; default the stock top)";
        case OpType::Contour2D: case OpType::Chamfer2D: return "regions (outer + holes) and/or closed contours";
        case OpType::Pocket2D: case OpType::Adaptive2D: return "regions (outer + island holes)";
        case OpType::Slot: case OpType::Trace: return "contours (centrelines)";
        case OpType::Engrave: return "contours (centrelines); regions (closed areas) with vcarve";
        case OpType::Bore2D: return "holes [{x, y, dia}] from cam_extract(kind=\"holes\"), or points [[x,y,z]] with `diameter`";
        case OpType::Drill: return "points [[x,y,z]]; axes [[i,j,k]] (one per point) for 5-axis holes";
        case OpType::ThreadMill: return "points [[x,y,z]]";
        case OpType::RotaryWrap: return "contours on the unrolled cylinder (x along part X, y = arc length)";
        case OpType::Swarf: return "rails [{bottom: [[x,y,z]...], top: [[x,y,z]...]}]";
        case OpType::Cut2D: return "contours";
        case OpType::Probe: return "points";
        case OpType::TurnGroove: return "grooves [{z_lo, z_hi, bottom_r, top_r?}] or [{face: true, r_in, r_out, z_bottom, z_top?}]; or a profile [[z, radius]...]";
        case OpType::TurnFace: case OpType::TurnRough: case OpType::TurnFinish:
        case OpType::TurnThread: case OpType::TurnPart: case OpType::TurnDrill:
            return "profile [[z, radius(, bulge)]...]";
        default: return "mesh {verts, tris} (3D ops)";
    }
}

const std::set<std::string> kGeometryKeys = {"regions", "contours", "points", "holes", "axes", "rails", "open_paths",
                                             "profile", "stock_profile", "grooves", "mesh", "faces", "max_dia"};
const std::set<std::string> kHeightKeys = {"clearance", "retract", "top", "bottom"};
const std::set<std::string> kLeadKeys = {"type", "radius", "length", "angle", "feed_scale"};
const std::set<std::string> kRampKeys = {"type", "angle", "diameter", "clearance"};

// Plausible names for real parameters, offered when an unknown one is refused.
std::string param_hint(const std::string& k) {
    static const std::vector<std::pair<const char*, const char*>> hints = {
        {"plunge_feed", "plunge"}, {"plunge_rate", "plunge"}, {"plungerate", "plunge"},
        {"z_feed", "plunge"}, {"feedrate", "feed"}, {"cut_feed", "feed"},
        {"spindle_speed", "rpm"}, {"speed", "rpm"}, {"spindle_rpm", "rpm"}, {"s", "rpm"},
        {"helix_radius", "ramp.diameter (twice the radius)"},
        {"helix_diameter", "ramp.diameter"}, {"ramp_diameter", "ramp.diameter"},
        {"ramp_angle", "ramp.angle"}, {"ramp_type", "ramp.type"},
        {"depth_per_pass", "stepdown"}, {"step_down", "stepdown"}, {"doc", "stepdown"},
        {"step_over", "stepover"}, {"woc", "stepover"},
        {"allowance", "stock_to_leave"}, {"finish_allowance", "stock_to_leave"},
        {"tabs", "tab_count"}, {"num_tabs", "tab_count"},
        {"climb", "direction"}, {"cut_direction", "direction"},
        {"compensation", "comp_side"}, {"comp", "comp_side"}, {"side", "comp_side"},
        {"offset_side", "comp_side"}, {"hole_diameter", "diameter (bore2d)"},
        {"bore_diameter", "diameter (bore2d)"}, {"dia", "diameter (bore2d)"},
        {"radius", "diameter (bore2d, twice the radius)"},
        {"depth", "heights.bottom"}, {"top", "heights.top"}, {"bottom", "heights.bottom"},
        {"clearance", "heights.clearance"}, {"retract", "heights.retract"},
        {"leadin", "lead_in"}, {"lead", "lead_in"}, {"leadout", "lead_out"},
        {"tool", "tool_number"}, {"t", "tool_number"},
    };
    std::string low = k;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const auto& [from, to] : hints) if (low == from) return to;
    return {};
}

void check_object_keys(const json& j, const std::set<std::string>& keys, const char* field) {
    if (!j.is_object()) return;
    std::vector<std::string> bad;
    for (auto it = j.begin(); it != j.end(); ++it)
        if (!keys.count(it.key())) bad.push_back(it.key());
    if (bad.empty()) return;
    std::string valid, unknown;
    for (const auto& k : keys) valid += (valid.empty() ? "" : ", ") + k;
    for (const auto& k : bad) unknown += (unknown.empty() ? "" : ", ") + k;
    throw OpError("invalid_op", std::string("unknown ") + field + " key(s): " + unknown +
                                    "; valid: " + valid,
                  json{{"field", field}, {"unknown", bad}});
}

// Validate an operation payload (or a partial update of one) and move op-specific
// top-level parameters into `extra`. Throws OpError naming every unknown parameter.
void normalize_operation(json& opj, OpType type) {
    if (!opj.is_object())
        throw OpError("invalid_op", "operation must be an object", json{{"operation", opj}});
    std::set<std::string> common;
    for (const auto& p : common_params()) common.insert(p.name);
    const auto& specific = specific_params(type);
    std::vector<std::string> unknown;
    json moved = json::object();
    for (auto it = opj.begin(); it != opj.end(); ++it) {
        const std::string& k = it.key();
        if (common.count(k)) continue;
        bool is_specific = false;
        for (const auto& p : specific) if (k == p.name) is_specific = true;
        if (is_specific) moved[k] = it.value();
        else unknown.push_back(k);
    }
    if (!unknown.empty()) {
        std::string msg = "unknown parameter(s) for " + std::string(to_string(type)) + ": ";
        json hints = json::object();
        for (size_t i = 0; i < unknown.size(); ++i) {
            msg += (i ? ", " : "") + unknown[i];
            const std::string h = param_hint(unknown[i]);
            if (!h.empty()) { msg += " (did you mean " + h + "?)"; hints[unknown[i]] = h; }
        }
        std::string valid;
        json names = json::array();
        for (const auto& p : common_params()) { valid += (valid.empty() ? "" : ", ") + std::string(p.name); names.push_back(p.name); }
        for (const auto& p : specific) { valid += ", " + std::string(p.name); names.push_back(p.name); }
        throw OpError("invalid_op", msg + ". Nothing was changed. Valid parameters: " + valid +
                                        " (cam_op_types documents each)",
                      json{{"unknown", unknown}, {"hints", hints}, {"valid", names}});
    }
    for (auto it = moved.begin(); it != moved.end(); ++it) {
        opj["extra"][it.key()] = it.value();
        opj.erase(it.key());
    }
    if (opj.contains("heights")) check_object_keys(opj["heights"], kHeightKeys, "heights");
    if (opj.contains("lead_in")) check_object_keys(opj["lead_in"], kLeadKeys, "lead_in");
    if (opj.contains("lead_out")) check_object_keys(opj["lead_out"], kLeadKeys, "lead_out");
    if (opj.contains("ramp")) check_object_keys(opj["ramp"], kRampKeys, "ramp");
    if (opj.contains("geometry")) {
        std::set<std::string> gkeys = kGeometryKeys;
        for (const auto& p : specific) gkeys.insert(p.name);
        check_object_keys(opj["geometry"], gkeys, "geometry");
    }
}

OpType op_type_of(const json& opj, OpType fallback) {
    if (!opj.contains("type")) return fallback;
    return Operation::from_json(json{{"type", opj["type"]}}).type;  // strict: refuses unknown types
}

static void require_whole_mesh(const Operation& op) {
    if (!op.geometry.contains("mesh")) return;
    try {
        trimesh_from_json(op.geometry["mesh"]);
    } catch (const std::invalid_argument& e) {
        throw OpError("invalid_geometry", e.what());
    }
}

static void check_stock(const Stock& st, const json& op) {
    const std::string why = stock_problem(st);
    if (!why.empty()) throw OpError("invalid_stock", why, op);
}
static void check_tool(const Tool& t, const json& op) {
    const std::string why = tool_problem(t);
    if (!why.empty()) throw OpError("invalid_tool", why, op);
}

// ── ops vocabulary ──
void apply_one(CamSession& s, const json& op, json& id_map) {
    std::string kind = op.value("op", std::string());
    Job& job = s.job;
    if (kind == "set_job") {
        if (op.contains("name")) job.name = op["name"].get<std::string>();
        if (op.contains("units")) job.units = op["units"].get<std::string>();
        if (op.contains("post")) job.post = op["post"].get<std::string>();
        if (op.contains("part")) {
            if (!op["part"].is_object() && !op["part"].is_null())
                throw OpError("invalid_op", "set_job part must be an object {doc_id, path, name}", op);
            job.part = op["part"].is_object() ? op["part"] : json::object();
        }
    } else if (kind == "set_post") {
        job.post = op.value("post", job.post);
        if (op.contains("post_options")) job.post_options = op["post_options"];
    } else if (kind == "add_setup") {
        Setup su = op.contains("setup") ? Setup::from_json(op["setup"]) : Setup{};
        check_stock(su.stock, op);
        if (su.id.empty()) su.id = new_id("setup");
        if (op.contains("ref")) id_map[op["ref"].get<std::string>()] = su.id;
        job.setups.push_back(su);
    } else if (kind == "update_setup") {
        Setup* su = find_setup(job, op.value("setup_id", std::string()));
        if (!su) throw OpError("unknown_setup", "no such setup", op);
        if (op.contains("name")) su->name = op["name"].get<std::string>();
        if (op.contains("machine")) su->machine = Machine::from_json(op["machine"]);
        if (op.contains("stock")) {
            su->stock = Stock::from_json(op["stock"]);
            check_stock(su->stock, op);
        }
        if (op.contains("wcs")) su->wcs = WCS::from_json(op["wcs"]);
        if (op.contains("workholding")) su->workholding = Workholding::from_json(op["workholding"]);
        if (op.contains("model_bodies")) {
            su->model_bodies.clear();
            for (auto& b : op["model_bodies"]) su->model_bodies.push_back(b.get<std::string>());
        }
    } else if (kind == "remove_setup") {
        std::string id = op.value("setup_id", std::string());
        job.setups.erase(std::remove_if(job.setups.begin(), job.setups.end(),
                                        [&](const Setup& x) { return x.id == id; }), job.setups.end());
        s.lastRemaining.erase(id);
    } else if (kind == "set_stock") {
        Setup& su = first_or(job, op.value("setup_id", std::string()));
        json stock_j = op.value("stock", json::object());
        if (stock_j.value("type", std::string()) == "from_sim") {
            std::string src = stock_j.value("setup_id", std::string());
            if (src.empty())
                throw OpError("invalid_op",
                              "from_sim stock requires setup_id of the source simulation", op);
            auto it = s.lastRemaining.find(src);
            if (it == s.lastRemaining.end())
                throw OpError("invalid_op",
                              "no simulation remaining stock for setup " + src +
                                  " — run cam_simulate first",
                              op);
            Stock st;
            st.type = StockType::FromSolid;
            st.solid = heightfield_to_mesh(it->second);
            st.material = stock_j.value("material", su.stock.material);
            if (!st.solid->verts.empty()) {
                st.min = st.solid->verts[0];
                st.max = st.solid->verts[0];
                for (const auto& v : st.solid->verts) {
                    st.min.x = std::min(st.min.x, v.x);
                    st.min.y = std::min(st.min.y, v.y);
                    st.min.z = std::min(st.min.z, v.z);
                    st.max.x = std::max(st.max.x, v.x);
                    st.max.y = std::max(st.max.y, v.y);
                    st.max.z = std::max(st.max.z, v.z);
                }
            }
            su.stock = std::move(st);
        } else {
            su.stock = Stock::from_json(stock_j);
            check_stock(su.stock, op);
        }
    } else if (kind == "set_wcs") {
        Setup& su = first_or(job, op.value("setup_id", std::string()));
        su.wcs = WCS::from_json(op.value("wcs", json::object()));
    } else if (kind == "set_machine") {
        Setup& su = first_or(job, op.value("setup_id", std::string()));
        su.machine = Machine::from_json(op.value("machine", json::object()));
    } else if (kind == "add_operation") {
        Setup& su = first_or(job, op.value("setup_id", std::string()));
        json opj = op.value("operation", json::object());
        normalize_operation(opj, op_type_of(opj, OpType::Contour2D));
        Operation o = Operation::from_json(opj);
        require_whole_mesh(o);
        if (o.id.empty()) o.id = new_id("op");
        if (op.contains("ref")) id_map[op["ref"].get<std::string>()] = o.id;
        su.operations.push_back(o);
    } else if (kind == "update_operation") {
        std::string oid = op.value("op_id", std::string());
        bool found = false;
        for (auto& su : job.setups)
            for (auto& o : su.operations)
                if (o.id == oid) {
                    json merged = o.settings_json();
                    if (op.contains("operation")) {
                        json patch = op["operation"];
                        normalize_operation(patch, op_type_of(patch, o.type));
                        if (patch.contains("extra")) {
                            json extra = merged["extra"];
                            extra.update(patch["extra"]);
                            patch["extra"] = extra;
                        }
                        merged.update(patch);
                    }
                    Operation updated = Operation::from_json(merged);
                    if (!merged.contains("geometry")) updated.geometry = o.geometry;
                    o = std::move(updated);
                    require_whole_mesh(o);
                    o.id = oid;
                    found = true;
                }
        if (!found) throw OpError("unknown_op", "no such operation: " + oid, op);
    } else if (kind == "remove_operation") {
        std::string oid = op.value("op_id", std::string());
        for (auto& su : job.setups)
            su.operations.erase(std::remove_if(su.operations.begin(), su.operations.end(),
                                               [&](const Operation& x) { return x.id == oid; }),
                                su.operations.end());
    } else if (kind == "reorder_operations") {
        Setup& su = first_or(job, op.value("setup_id", std::string()));
        std::vector<Operation> reordered;
        if (op.contains("order"))
            for (auto& idj : op["order"]) {
                std::string id = idj.get<std::string>();
                for (auto& o : su.operations) if (o.id == id) reordered.push_back(o);
            }
        if (reordered.size() == su.operations.size()) su.operations = reordered;
    } else if (kind == "add_tool") {
        Tool t = Tool::from_json(op.value("tool", json::object()));
        check_tool(t, op);
        if (op.contains("ref")) id_map[op["ref"].get<std::string>()] = std::to_string(t.number);
        // replace if number exists
        bool repl = false;
        for (auto& e : job.tools.tools) if (e.number == t.number) { e = t; repl = true; }
        if (!repl) job.tools.tools.push_back(t);
    } else if (kind == "update_tool") {
        int num = op.value("number", 0);
        for (auto& e : job.tools.tools)
            if (e.number == num) {
                json merged = e.to_json();
                if (op.contains("tool")) merged.update(op["tool"]);
                Tool t = Tool::from_json(merged);
                t.number = num;
                check_tool(t, op);
                e = t;
            }
    } else if (kind == "remove_tool") {
        int num = op.value("number", 0);
        job.tools.tools.erase(std::remove_if(job.tools.tools.begin(), job.tools.tools.end(),
                                             [&](const Tool& x) { return x.number == num; }),
                              job.tools.tools.end());
    } else {
        throw OpError("invalid_op", "unknown CAM op: " + kind, op);
    }
}

}  // namespace

bool dirty_document_count(std::uint64_t& count) {
    std::unique_lock<std::mutex> lock(g_mtx, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    for (const auto& [id, session] : g_store) if (session.dirty) ++count;
    return true;
}

// ───────────────────────────────────────────────────────── public RPCs ──
json cam_new(const json& params) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession s;
    s.job.id = new_id("cam");
    s.job.name = params.value("name", std::string("CAM Job"));
    s.job.units = params.value("units", std::string("mm"));
    s.job.post = params.value("post", std::string("grbl"));
    if (params.contains("part") && params["part"].is_object()) s.job.part = params["part"];
    std::string doc_id = s.job.id;
    g_store[doc_id] = std::move(s);
    return json{{"doc_id", doc_id}, {"revision", g_store[doc_id].revision}, {"tree", tree_of(g_store[doc_id].job)}};
}

json cam_apply_ops(const std::string& doc_id, long base_revision, const json& ops) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    if (base_revision >= 0 && base_revision != s.revision)
        throw OpError("stale_revision", "document changed since base_revision",
                      json{{"base", base_revision}, {"current", s.revision}});
    snapshot(s);
    json id_map = json::object();
    const json& list = ops.is_array() ? ops : (ops.contains("ops") ? ops["ops"] : json::array());
    // apply_one mutates in place. Even a later refused op must not let an
    // already-applied edit disappear at cell exit.
    s.dirty = true;
    for (auto& op : list) apply_one(s, op, id_map);
    s.revision += 1;
    s.stale = true;
    s.cache.clear();
    s.generation_warnings.clear();
    return json{{"revision", s.revision}, {"id_map", id_map}, {"tree", tree_of(s.job)}};
}

json cam_undo(const std::string& doc_id) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    if (s.undo.empty()) return json{{"revision", s.revision}, {"tree", tree_of(s.job)}, {"noop", true}};
    push_history(s.redo, s.job);
    s.job = s.undo.back().job;
    s.undo.pop_back();
    s.revision += 1;
    s.dirty = true;
    s.cache.clear(); s.generation_warnings.clear(); s.stale = true;
    return json{{"revision", s.revision}, {"tree", tree_of(s.job)}};
}
json cam_redo(const std::string& doc_id) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    if (s.redo.empty()) return json{{"revision", s.revision}, {"tree", tree_of(s.job)}, {"noop", true}};
    push_history(s.undo, s.job);
    s.job = s.redo.back().job;
    s.redo.pop_back();
    s.revision += 1;
    s.dirty = true;
    s.cache.clear(); s.generation_warnings.clear(); s.stale = true;
    return json{{"revision", s.revision}, {"tree", tree_of(s.job)}};
}
json cam_tree(const std::string& doc_id) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    int nops = 0;
    for (auto& su : s.job.setups) nops += (int)su.operations.size();
    return json{{"revision", s.revision}, {"tree", tree_of(s.job)},
                {"path", s.path}, {"dirty", s.dirty},
                {"stats", json{{"setups", s.job.setups.size()}, {"operations", nops},
                               {"tools", s.job.tools.tools.size()}}}};
}
bool cam_close(const std::string& doc_id) {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_store.erase(doc_id) > 0;
}
json cam_describe(const std::string& doc_id) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    return json{{"doc_id", doc_id}, {"name", s.job.name}, {"revision", s.revision},
                {"setups", s.job.setups.size()}, {"post", s.job.post}};
}

json cam_job_json(const std::string& doc_id) {
    std::lock_guard<std::mutex> lk(g_mtx);
    return must(doc_id).job.to_json();
}

// A toolpath without its moves (a finishing pass has tens of thousands): how many of each kind.
static json toolpath_summary(const Toolpath& tp) {
    std::map<std::string, int> kinds;
    for (const Move& m : tp.moves) ++kinds[to_string(m.kind)];
    json j = tp.summary_json();
    j["move_count"] = tp.moves.size();
    j["moves_by_kind"] = kinds;
    return j;
}

json cam_generate(const std::string& doc_id, const json& params) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    std::string setup_id = params.value("setup_id", std::string());
    std::string op_id = params.value("op_id", std::string());
    const bool include_moves = params.value("include_moves", true);
    const bool pack_moves = params.value("pack_moves", false);
    json warnings = json::array();
    json out = json::array();
    s.cache.clear();
    s.generation_warnings.clear();
    for (Setup& su : s.job.setups) {
        if (!setup_id.empty() && su.id != setup_id) continue;
        std::vector<Toolpath> tps;
        if (!op_id.empty()) {
            for (const Operation& op : su.operations)
                if (op.id == op_id && !op.suppressed) {
                    OpContext ctx = make_ctx(su, s.job.tools, op.tool_number);
                    GenResult r = generate(op, ctx);
                    if (r.ok && !r.path.moves.empty()) tps.push_back(std::move(r.path));
                    else warnings.push_back(json{{"op", op.id},
                                                 {"error", r.ok ? "no toolpath moves generated" : r.error}});
                }
        } else {
            json per_setup = json::array();
            tps = generate_setup(s.job, su, &per_setup);
            for (const auto& entry : per_setup) warnings.push_back(entry);
            s.generation_warnings[su.id] = std::move(per_setup);
        }
        for (auto& tp : tps) {
            if (include_moves && !pack_moves) { out.push_back(tp.to_json()); continue; }
            out.push_back(toolpath_summary(tp));
            if (include_moves) out.back()["packed_moves"] = tp.packed_moves();
        }
        if (op_id.empty()) s.cache[su.id] = std::move(tps);
    }
    s.stale = !op_id.empty();
    json stats{{"count", out.size()}};
    return json{{"toolpaths", std::move(out)}, {"warnings", std::move(warnings)}, {"stats", std::move(stats)}};
}

json cam_simulate(const std::string& doc_id, const json& params, const TriMesh* part) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    std::string setup_id = params.value("setup_id", std::string());
    SimOptions so;
    if (params.contains("options")) {
        const json& o = params["options"];
        so.resolution = o.value("resolution", so.resolution);
        so.check_gouge = o.value("check_gouge", so.check_gouge);
        so.check_rapid = o.value("check_rapid", so.check_rapid);
        so.check_holder = o.value("check_holder", so.check_holder);
        so.gouge_tol = o.value("gouge_tol", so.gouge_tol);
        so.frames = o.value("frames", so.frames);
    }
    bool include_field = params.value("include_field", false);
    TriMesh given;
    if (!part && params.contains("part_mesh")) given = trimesh_from_json(params["part_mesh"]);
    json results = json::array();
    for (Setup& su : s.job.setups) {
        if (!setup_id.empty() && su.id != setup_id) continue;
        const auto& tps = ensure_setup(s, su);
        so.spindle_dwell_s = post_spindle_dwell_s(post_dialect(s.job.post), su.machine);
        SimResult r = simulate_setup(su, s.job.tools, tps, part ? *part : given, so);
        s.lastRemaining[su.id] = r.remaining;
        json rj = r.to_json(include_field);
        rj["setup_id"] = su.id;
        json& notes = rj["warnings"];
        rj["incomplete"] = append_generation_warnings(notes, s.generation_warnings.at(su.id));
        results.push_back(std::move(rj));
    }
    s.stale = false;
    return json{{"results", results}};
}

// Post options for a call: the job's own post options (the machine profile's controller
// settings, applied while the job's dialect is used), then the call's `options` over them.
static PostOptions post_options_for(const Job& job, const std::string& dialect, const json& params) {
    PostOptions po;
    json overrides = json::object();
    if (dialect == job.post && job.post_options.is_object() && job.post_options.contains("overrides") &&
        job.post_options["overrides"].is_object())
        overrides = job.post_options["overrides"];
    if (params.contains("options")) {
        const json& o = params["options"];
        po.sequence_numbers = o.value("sequence_numbers", po.sequence_numbers);
        po.comments = o.value("comments", po.comments);
        po.metric = o.value("metric", po.metric);
        po.program_name = o.value("program_name", po.program_name);
        po.program_number = o.value("program_number", po.program_number);
        po.multiaxis_mode = o.value("multiaxis_mode", po.multiaxis_mode);
        po.multiaxis_tolerance = o.value("multiaxis_tolerance", po.multiaxis_tolerance);
        if (o.contains("overrides") && o["overrides"].is_object()) overrides.merge_patch(o["overrides"]);
    }
    po.overrides = overrides;
    return po;
}

json cam_post(const std::string& doc_id, const json& params) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    std::string dialect = params.value("dialect", s.job.post);
    std::string setup_id = params.value("setup_id", std::string());
    PostOptions po = post_options_for(s.job, dialect, params);
    const auto reply = [&](PostResult r) {
        json digest;
        if (!params.value("include_gcode", true)) {
            digest = gcode_digest(r.gcode);
            r.gcode = std::string();
        }
        json result = std::move(r).to_json();
        if (!digest.is_null()) {
            result.erase("gcode");
            result["gcode_digest"] = std::move(digest);
        }
        return result;
    };
    // Keep diagnostics paired with cached toolpaths even after an earlier generate/simulate.
    for (Setup& su : s.job.setups) ensure_setup(s, su);
    s.stale = false;
    json generated = json::array();
    if (!setup_id.empty()) {
        Setup* su = find_setup(s.job, setup_id);
        if (!su) throw OpError("unknown_setup", "no such setup", params);
        json result = reply(post_setup(*su, s.job.tools, dialect, s.cache.at(su->id), po));
        result["incomplete"] = append_generation_warnings(result["warnings"],
                                                            s.generation_warnings.at(su->id));
        return result;
    }
    SetupPaths per;
    for (auto& su : s.job.setups) {
        per.push_back(s.cache.at(su.id));
        for (const auto& entry : s.generation_warnings.at(su.id)) generated.push_back(entry);
    }
    // post_job posts with job.post; honor the per-call `dialect` override by posting against
    // a copy whose default dialect is the requested one.
    Job jd = s.job;
    jd.post = dialect;
    json result = reply(post_job(jd, per, po));
    result["incomplete"] = append_generation_warnings(result["warnings"], generated);
    return result;
}

json cam_setup_sheet(const std::string& doc_id, const json& params) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    std::string dialect = params.value("dialect", s.job.post);
    json generated = json::array();
    for (Setup& su : s.job.setups) ensure_setup(s, su);
    s.stale = false;
    SetupPaths per;
    for (auto& su : s.job.setups) {
        per.push_back(s.cache.at(su.id));
        for (const auto& entry : s.generation_warnings.at(su.id)) generated.push_back(entry);
    }
    json result = setup_sheet(s.job, per, dialect).to_json();
    result["warnings"] = json::array();
    result["incomplete"] = append_generation_warnings(result["warnings"], generated);
    return result;
}

// ── stateless inline helpers (parity harness / MCP) ──
json cam_generate_inline(const json& params) {
    Job job = Job::from_json(params.value("job", json::object()));
    json warnings = json::array();
    json out = json::array();
    int si = params.value("setup_index", 0);
    std::string op_id = params.value("op_id", std::string());
    if (si < 0 || si >= (int)job.setups.size())
        throw OpError("invalid_op", "setup_index out of range", params);
    Setup& su = job.setups[si];
    for (const Operation& op : su.operations) {
        if (op.suppressed) continue;
        if (!op_id.empty() && op.id != op_id) continue;
        OpContext ctx = make_ctx(su, job.tools, op.tool_number);
        GenResult r = generate(op, ctx);
        if (r.ok && !r.path.moves.empty()) out.push_back(r.path.to_json());
        else warnings.push_back(json{{"op", op.id},
                                     {"error", r.ok ? "no toolpath moves generated" : r.error}});
    }
    return json{{"toolpaths", out}, {"warnings", warnings}};
}
json cam_post_inline(const json& params) {
    Job job = Job::from_json(params.value("job", json::object()));
    std::string dialect = params.value("dialect", job.post);
    std::vector<Toolpath> tps;
    if (params.contains("toolpaths"))
        for (auto& t : params["toolpaths"]) tps.push_back(Toolpath::from_json(t));
    if (job.setups.empty()) throw OpError("invalid_op", "job has no setups", params);
    PostResult r = post_setup(job.setups.front(), job.tools, dialect, tps, post_options_for(job, dialect, params));
    return std::move(r).to_json();
}

// ── reference data ──
json cam_post_dialects() { return json{{"dialects", post_dialects_json()}}; }
json cam_materials() { return CuttingDB::builtin().to_json(); }
json cam_tool_types() {
    json a = json::array();
    for (int i = 0; i <= (int)ToolType::Probe; ++i) {
        ToolType t = (ToolType)i;
        a.push_back(json{{"id", to_string(t)}, {"class", tool_class(t)}});
    }
    return json{{"tool_types", a}};
}
json cam_op_types() {
    json a = json::array();
    for (int i = 0; i <= (int)OpType::MultiAxisFinish; ++i) {
        const OpType t = (OpType)i;
        json specific = json::object();
        for (const auto& p : specific_params(t))
            specific[p.name] = json{{"type", p.type}, {"doc", p.doc}};
        a.push_back(json{{"id", to_string(t)}, {"geometry", geometry_doc(t)},
                         {"specific_params", specific}});
    }
    json common = json::object();
    for (const auto& p : common_params()) common[p.name] = json{{"type", p.type}, {"doc", p.doc}};
    return json{{"op_types", a}, {"common_params", common},
                {"note", "Every operation accepts common_params; specific_params apply to that type "
                         "and may be given at the top level. Any other name is refused."}};
}

json cam_machines() { return MachineDB::builtin().to_json(); }

json cam_nest(const json& params) {
    try {
        return cut::nest_request(params);
    } catch (const std::invalid_argument& e) {
        throw OpError("invalid_params", e.what());
    } catch (const json::exception& e) {
        throw OpError("invalid_params", std::string("nest: ") + e.what());
    }
}

json cam_feeds(const std::string& doc_id, const json& params) {
    // Read the library (file I/O) before taking the session lock.
    const std::string library_id = params.value("library_tool", std::string());
    Tool lib_tool;
    if (!library_id.empty()) lib_tool = library_tool(library_id);
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    int tool_number = library_id.empty() ? params.value("tool_number", 0) : lib_tool.number;
    if (library_id.empty() && tool_number <= 0)
        throw OpError("invalid_op", "cam_feeds requires tool_number or library_tool", params);
    const Tool* tool = library_id.empty() ? s.job.tools.find(tool_number) : &lib_tool;
    if (!tool)
        throw OpError("unknown_tool", "no tool T" + std::to_string(tool_number) + " in job", params);

    std::string setup_id = params.value("setup_id", std::string());
    Setup* su = nullptr;
    if (!setup_id.empty()) {
        su = find_setup(s.job, setup_id);
        if (!su) throw OpError("unknown_setup", "no such setup", params);
    } else if (!s.job.setups.empty()) {
        su = &s.job.setups.front();
    }

    std::string material = params.value("material", std::string());
    if (material.empty())
        material = su ? su->stock.material : std::string("aluminum");

    const CuttingDB& db = CuttingDB::builtin();
    if (!db.find(material)) {
        auto ids = db.material_ids();
        std::string list;
        for (size_t i = 0; i < ids.size(); ++i) {
            if (i) list += ", ";
            list += ids[i];
        }
        throw OpError("unknown_material",
                      "unknown material '" + material + "'; valid ids: " + list,
                      json{{"material", material}, {"valid", ids}});
    }

    Machine mach = su ? su->machine : MachineDB::fallback();
    Operation op;
    op.tool_number = tool_number;
    // operation: "roughing"|"finishing" — mild bias via OpType when no concrete op.
    std::string operation = params.value("operation", std::string("roughing"));
    op.type = (operation == "finishing") ? OpType::Contour2D : OpType::Pocket2D;

    // Prefer a real op on the setup that uses this tool (for heights/overrides).
    if (su && library_id.empty()) {
        for (const Operation& cand : su->operations) {
            if (cand.tool_number == tool_number && !cand.suppressed) {
                op = cand;
                break;
            }
        }
    }

    if (op.extra.value("feed_mode", std::string("per_min")) == "per_rev" &&
        mach.kind != MachineKind::Lathe)
        throw OpError("invalid_op", "G95 feed requires a lathe machine", params);
    Feeds f = compute_feeds(mach, *tool, op, material, db);
    json result = f.to_json();
    if (op.extra.value("feed_mode", std::string("per_min")) == "per_rev") {
        double rpm = op.rpm > 0 ? op.rpm : f.rpm;
        if (rpm <= 0)
            throw OpError("invalid_op", "G95 feed requires positive spindle rpm", params);
        result["feed"] = f.feed / rpm;
        result["feed_mode"] = "per_rev";
    }
    return result;
}

json cam_audit(const std::string& doc_id, const json& params) {
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);

    std::string setup_id = params.value("setup_id", std::string());
    std::string dialect = params.value("dialect", s.job.post);
    std::string machine_id = params.value("machine", std::string());
    std::string gcode = params.value("gcode", std::string());
    std::string source = gcode.empty() ? "cam_post" : "supplied";

    // Resolve machine profile.
    const MachineDB& mdb = MachineDB::builtin();
    const MachineRecord* rec = machine_id.empty() ? nullptr : mdb.find_record(machine_id);
    Machine profile = rec ? rec->machine : MachineDB::fallback();
    std::string profile_id = rec ? rec->id : std::string("benchtop_vmc");
    if (rec) {
        // Prefer the record's post dialect when caller omitted dialect and job has default.
        if (!params.contains("dialect") && !rec->post_dialect.empty())
            dialect = rec->post_dialect;
    }

    // Ensure toolpaths and their diagnostics are drawn from the same generation.
    std::vector<std::reference_wrapper<const Toolpath>> tps;
    json generated = json::array();
    if (!setup_id.empty()) {
        Setup* su = find_setup(s.job, setup_id);
        if (!su) throw OpError("unknown_setup", "no such setup", params);
        const auto& paths = ensure_setup(s, *su);
        tps.assign(paths.begin(), paths.end());
        generated = s.generation_warnings.at(su->id);
        s.stale = false;
        // When no explicit machine profile, use setup machine limits as envelope.
        if (!rec) {
            profile = su->machine;
            profile_id = "setup";
        }
    } else {
        for (Setup& su : s.job.setups) ensure_setup(s, su);
        s.stale = false;
        for (auto& su : s.job.setups) {
            const auto& paths = s.cache.at(su.id);
            tps.insert(tps.end(), paths.begin(), paths.end());
            for (const auto& entry : s.generation_warnings.at(su.id)) generated.push_back(entry);
        }
        if (!rec && !s.job.setups.empty()) {
            profile = s.job.setups.front().machine;
            profile_id = "setup";
        }
    }

    std::string post_error;
    double post_est = -1;
    // Empty gcode → run the same post path as cam_post in-memory.
    if (gcode.empty()) {
        PostOptions po = post_options_for(s.job, dialect, params);
        if (!setup_id.empty()) {
            Setup* su = find_setup(s.job, setup_id);
            if (!su) throw OpError("unknown_setup", "no such setup", params);
            PostResult r = post_setup(*su, s.job.tools, dialect, s.cache.at(su->id), po);
            gcode = std::move(r.gcode);
            post_est = r.est_time_s;
            if (!r.ok)
                post_error = r.error.empty() ? "post failed" : r.error;
        } else {
            SetupPaths per;
            for (auto& su : s.job.setups) per.push_back(s.cache.at(su.id));
            Job jd = s.job;
            jd.post = dialect;
            PostResult r = post_job(jd, per, po);
            gcode = std::move(r.gcode);
            post_est = r.est_time_s;
            if (!r.ok)
                post_error = r.error.empty() ? "post failed" : r.error;
        }
    }

    // Build a job view scoped to the setup when setup_id is set (stock/tools still full).
    Job audit_job = s.job;
    if (!setup_id.empty()) {
        Setup* su = find_setup(s.job, setup_id);
        if (su) {
            audit_job.setups.clear();
            audit_job.setups.push_back(*su);
        }
    }

    json result = audit_program(audit_job, gcode, dialect, profile, tps, source, profile_id);
    // The program cam_post wrote is timed by cam_post's estimator, so cam_audit, cam_post
    // and cam_simulate report one figure (an explicit machine profile re-times it).
    if (post_est >= 0 && !rec) result["stats"]["est_time_s"] = post_est;
    if (!post_error.empty()) {
        result["errors"].push_back("post: " + post_error);
        result["ok"] = false;
    }
    if (append_generation_warnings(result["warnings"], generated, &result["errors"]))
        result["ok"] = false;
    return result;
}

// ── save / open (.cam+ ZIP via miniz) ──
namespace {
// Adds up what a job.json would take as parsed values, building none of them. A number in a mesh
// takes 16 bytes; "{}," takes 80 from three bytes of text.
struct JobTextCheck final : nlohmann::json_sax<json> {
    std::size_t bytes = 0;
    int depth = 0;
    const char* refusal = nullptr;

    bool add(std::size_t n) {
        bytes += n;
        if (bytes > kMaxJobValueBytes) refusal = "it would take more than 512 MB of memory";
        return !refusal;
    }
    bool open(std::size_t n) {
        if (depth++ > kMaxJobDepth) refusal = "it is nested too deeply";
        return !refusal && add(sizeof(json) + n);
    }
    bool null() override { return add(sizeof(json)); }
    bool boolean(bool) override { return add(sizeof(json)); }
    bool number_integer(number_integer_t) override { return add(sizeof(json)); }
    bool number_unsigned(number_unsigned_t) override { return add(sizeof(json)); }
    bool number_float(number_float_t, const string_t&) override { return add(sizeof(json)); }
    bool string(string_t& v) override { return add(sizeof(json) + 48 + v.size()); }
    bool binary(binary_t&) override { return false; }
    bool start_object(std::size_t) override { return open(64); }
    bool key(string_t& v) override { return add(80 + v.size()); }
    bool end_object() override { --depth; return true; }
    bool start_array(std::size_t) override { return open(32); }
    bool end_array() override { --depth; return true; }
    bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception&) override {
        return false;  // json::parse reports it
    }
};
}  // namespace

// Why cam_open would refuse this job.json, or "". cam_save asks the same.
static std::string job_text_problem(const std::string& data) {
    if (data.size() > kMaxJobBytes)
        return "it has " + std::to_string(data.size() >> 20) + " MB of data, and the limit is 256 MB";
    JobTextCheck check;
    json::sax_parse(data, &check);
    return check.refusal ? check.refusal : "";
}

// Appends `object` as dump() writes it, except for the values that `write` appends itself.
template <class Write>
static void append_object(std::string& out, const json& object, Write write) {
    char before = '{';
    for (auto it = object.begin(); it != object.end(); ++it) {
        out += before;
        before = ',';
        (out += json(it.key()).dump()) += ':';
        if (!write(it.key())) out += it->dump();
    }
    out += '}';
}

// The text of job.to_json() with the fields of `head`, without a second copy of the geometry.
static std::string job_text(const json& head, const Job& job) {
    std::string out;
    const auto operation = [&](const Operation& op) {
        json settings = op.settings_json();
        settings["geometry"] = nullptr;
        append_object(out, settings, [&](const std::string& key) {
            if (key == "geometry") out += op.geometry->dump();
            return key == "geometry";
        });
    };
    const auto setup = [&](const Setup& su) {
        Setup rest = su;
        rest.operations.clear();
        append_object(out, rest.to_json(), [&](const std::string& key) {
            if (key != "operations") return false;
            out += '[';
            for (const Operation& op : su.operations) {
                if (&op != &su.operations.front()) out += ',';
                operation(op);
            }
            out += ']';
            return true;
        });
    };
    append_object(out, head, [&](const std::string& key) {
        if (key != "setups") return false;
        out += '[';
        for (const Setup& su : job.setups) {
            if (&su != &job.setups.front()) out += ',';
            setup(su);
        }
        out += ']';
        return true;
    });
    return out;
}

// Writes the archive beside `path` and puts it in place once it is complete.
static void write_job_archive(const std::filesystem::path& path, const std::string& data) {
    namespace fs = std::filesystem;
    static std::atomic<unsigned> serial{0};
    struct Staged {
        fs::path path;
        ~Staged() { std::error_code ignored; fs::remove(path, ignored); }
    } staged{path.parent_path() / (".cam-save-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
        std::to_string(serial.fetch_add(1)))};
    const auto write = [&](mz_uint level) {
        mz_zip_archive zip{};
        // A wide path on Windows: a narrow one loses any name outside the code page.
        std::unique_ptr<std::FILE, decltype(&std::fclose)> out(
#ifdef _WIN32
            _wfopen(staged.path.c_str(), L"wb"), &std::fclose);
#else
            std::fopen(staged.path.c_str(), "wb"), &std::fclose);
#endif
        if (!out || !mz_zip_writer_init_cfile(&zip, out.get(), 0))
            throw OpError("io_error", "cannot open file for write: " + path.u8string(), json::object());
        mz_zip_archive_file_stat job{};
        bool ok = mz_zip_writer_add_mem(&zip, "job.json", data.data(), data.size(), level);
        ok = ok && mz_zip_reader_file_stat(&zip, 0, &job);
        ok = ok && mz_zip_writer_add_mem(&zip, "MANIFEST", "chudware-cam/1\n", 12, MZ_BEST_COMPRESSION);
        ok = mz_zip_writer_finalize_archive(&zip) && ok;
        mz_zip_writer_end(&zip);
        ok = std::fflush(out.get()) == 0 && ok;
        ok = std::fclose(out.release()) == 0 && ok;
        if (!ok) throw OpError("io_error", "failed to write .cam+ archive", json::object());
        return (job.m_uncomp_size - 1) / job.m_comp_size < kMaxCompressionRatio;
    };
    // cam_open refuses data that is packed tighter than the ratio limit, so that is stored as it is.
    if (!write(MZ_DEFAULT_LEVEL)) write(MZ_NO_COMPRESSION);
    std::error_code ec;
    const fs::path target = fs::is_symlink(path, ec) ? fs::weakly_canonical(path, ec) : path;
    if (const auto status = fs::status(target, ec); fs::exists(status))
        fs::permissions(staged.path, status.permissions(), ec);
    ec.clear();
    chudware::platform::replaceFile(staged.path, target, ec);
    if (ec) throw OpError("io_error", "cannot replace " + path.u8string() + ": " + ec.message(), json::object());
}

json cam_save(const std::string& doc_id, const std::string& path_in, const std::string& part_file) {
    namespace fs = std::filesystem;
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    std::string path = path_in.empty() ? s.path : path_in;
    if (path.empty()) throw OpError("io_error", "no path for cam_save", json::object());
    // The bound part travels as a file reference relative to the job's folder; its doc_id
    // names a session of this run only (contracts/doc_ops.md §45).
    std::string part = part_file;
    if (part.empty() && s.job.part.is_object() && s.job.part.contains("path") &&
        s.job.part["path"].is_string() &&
        fs::u8path(s.job.part["path"].get<std::string>()).is_absolute())
        part = s.job.part["path"].get<std::string>();
    Job settings = s.job;
    settings.setups.clear();
    json job = settings.to_json();
    if (part_file.empty() && chudware::util::networkRefRefused(
                                 part, fs::absolute(fs::u8path(path)).parent_path())) {
        job["part"].erase("found");  // the reference stays as it was stored
    } else if (!part.empty()) {
        const auto file = chudware::platform::onDiskSpelling(fs::absolute(fs::u8path(part)).lexically_normal());
        const auto folder = chudware::platform::onDiskSpelling(
            fs::absolute(fs::u8path(path)).parent_path().lexically_normal());
        if (!job["part"].is_object()) job["part"] = json::object();
        job["part"]["path"] = chudware::util::portableRef(file, folder);
        job["part"].erase("doc_id");
        job["part"].erase("found");
        const auto root = chudware::util::findProjectRoot(folder);
        if (const auto in_project = chudware::util::projectRef(file, root); !in_project.empty()) {
            job["part"]["project_path"] = in_project;
            job["part"]["project_root"] = chudware::util::projectClimb(folder, root);
        }
        if (!s.job.part.is_object()) s.job.part = json::object();
        s.job.part["path"] = chudware::util::nativeUtf8(file);
    }
    const std::string data = job_text(job, s.job);
    if (const std::string problem = job_text_problem(data); !problem.empty())
        throw OpError("io_error", "the job was not saved because it could not be opened again: " + problem +
                                      ". Split it into several jobs; 3D operations take the most.",
                      json::object());
    write_job_archive(fs::u8path(path), data);
    s.path = path;
    s.dirty = false;
    return json{{"path", path}};
}
json cam_open(const std::string& path) {
    // This does not touch session state: do not serialize other CAM documents
    // behind untrusted archive I/O, inflation, JSON parsing or tree construction.
    CamSession s;
    {
        std::string data = read_zip_member(path, "job.json", "cam_open", kMaxJobBytes);
        try {
            if (const std::string problem = job_text_problem(data); !problem.empty())
                throw std::runtime_error("job.json parse work limit exceeded: " + problem);
            json job = json::parse(data);
            std::string().swap(data);
            // Parts without a bound of their own move to the job instead of being copied. Geometry is
            // most of a large one.
            json post_options;
            if (job.is_object() && job.contains("post_options")) post_options.swap(job["post_options"]);
            std::vector<json> geometry;
            if (job.is_object() && job.contains("setups"))
                for (json& setup : job["setups"])
                    if (setup.is_object() && setup.contains("operations"))
                        for (json& operation : setup["operations"]) {
                            geometry.emplace_back();
                            if (operation.is_object() && operation.contains("geometry"))
                                geometry.back().swap(operation["geometry"]);
                        }
            s.job = Job::from_json(job);
            if (post_options.is_object()) s.job.post_options = std::move(post_options);
            auto next = geometry.begin();
            for (Setup& setup : s.job.setups)
                for (Operation& operation : setup.operations) {
                    if (next->is_object()) operation.geometry = std::move(*next);
                    ++next;
                }
        } catch (const std::exception& e) {
            throw OpError("parse_error", std::string("bad job.json: ") + e.what(), json::object());
        }
    }
    // The stored part reference, read the way any OS wrote it, against the job's folder.
    // With a file to go by, a stored doc_id (a session of the run that saved the job) is
    // dropped: the caller binds the open document of that file instead.
    if (s.job.part.is_object()) {
        if (s.job.part.contains("path") && s.job.part["path"].is_string()) {
            s.job.part.erase("doc_id");
            namespace fs = std::filesystem;
            const auto folder = fs::absolute(fs::u8path(path)).parent_path().lexically_normal();
            const auto climb = s.job.part.find("project_root");
            const auto found = chudware::util::resolveStoredRef(
                s.job.part["path"].get<std::string>(), folder,
                s.job.part.value("project_path", std::string()),
                chudware::util::projectRootFor(
                    climb != s.job.part.end() && climb->is_string()
                        ? &climb->get_ref<const std::string&>() : nullptr, folder));
            if (!found.path.empty()) s.job.part["path"] = chudware::util::nativeUtf8(found.path);
            s.job.part["found"] = found.found;
            s.job.part.erase("project_path");
            s.job.part.erase("project_root");
        }
    }
    s.path = path;
    s.dirty = false;
    json result{{"revision", s.revision}, {"tree", tree_of(s.job)}};
    std::lock_guard<std::mutex> lk(g_mtx);
    if (s.job.id.empty()) {
        s.job.id = new_id("cam");
        result["tree"]["id"] = s.job.id;
    }
    const std::string doc_id = new_id("cam");  // session id, not persistent job.id
    result["doc_id"] = doc_id;
    g_store.emplace(doc_id, std::move(s));
    return result;
}

json cam_bind_part(const std::string& doc_id, const json& part) {
    if (!part.is_object()) throw OpError("invalid_op", "cam_bind_part: part must be an object", part);
    std::lock_guard<std::mutex> lk(g_mtx);
    CamSession& s = must(doc_id);
    s.job.part = part;
    return json{{"revision", s.revision}, {"tree", tree_of(s.job)}};
}

json cam_sheet_setup(const json& params) {
    sheet::FlatBlank blank;
    sheet::CutOptions options;
    std::string doc_id, name, setup_name, post;
    try {
        doc_id = params.value("cam_doc_id", std::string());
        name = params.value("name", std::string("Sheet metal CAM"));
        setup_name = params.value("setup_name", std::string());
        post = params.value("post", std::string());
        if (!params.contains("flat")) throw std::invalid_argument("flat is required");
        blank = sheet::FlatBlank::from_json(params["flat"]);
        const std::string process = params.value("process", std::string("laser"));
        if (process == "laser") options.process = MachineKind::Laser;
        else if (process == "plasma") options.process = MachineKind::Plasma;
        else if (process == "waterjet") options.process = MachineKind::Waterjet;
        else throw std::invalid_argument("process must be laser, plasma or waterjet");
        options.margin = params.value("margin", options.margin);
        if (!(options.margin >= 0)) throw std::invalid_argument("margin must be >= 0");
        options.etch_bends = params.value("etch_bends", false);
        if (params.contains("kerf")) {
            options.kerf = params["kerf"].get<double>();
            if (!(options.kerf >= 0)) throw std::invalid_argument("kerf must be >= 0");
        }
    } catch (const std::invalid_argument& e) {
        throw OpError("invalid_op", std::string("cam_sheet_setup: ") + e.what());
    } catch (const json::exception& e) {
        throw OpError("invalid_op", std::string("cam_sheet_setup: ") + e.what());
    }
    sheet::CutSetup cut = sheet::cut_setup(blank, options);

    std::lock_guard<std::mutex> lk(g_mtx);
    const bool created = doc_id.empty();
    if (created) {
        CamSession fresh;
        fresh.job.id = new_id("cam");
        fresh.job.name = name;
        doc_id = fresh.job.id;
        g_store[doc_id] = std::move(fresh);
    }
    CamSession& s = must(doc_id);
    if (!created) snapshot(s);
    // Reuse a head of the same type; otherwise take the next free tool number.
    int number = 0, highest = 0;
    for (const auto& t : s.job.tools.tools) {
        highest = std::max(highest, t.number);
        if (!number && t.type == cut.head.type) number = t.number;
    }
    if (!number) {
        number = highest + 1;
        cut.head.number = number;
        s.job.tools.tools.push_back(cut.head);
    }
    cut.setup.id = new_id("setup");
    if (!setup_name.empty()) cut.setup.name = setup_name;
    json op_ids = json::array();
    for (auto& op : cut.setup.operations) {
        op.id = new_id("op");
        op.tool_number = number;
        op_ids.push_back(op.id);
    }
    s.job.setups.push_back(cut.setup);
    // A new job would otherwise keep the milling "grbl" default, which gates the head with
    // spindle words and writes Z moves a GRBL laser has no axis for.
    if (!post.empty()) s.job.post = post;
    else if (created) s.job.post = sheet::default_post(options.process);
    s.dirty = true;
    s.revision += 1;
    s.stale = true;
    s.cache.clear();
    s.generation_warnings.clear();
    return json{{"doc_id", doc_id}, {"created", created}, {"revision", s.revision},
                {"setup_id", cut.setup.id}, {"op_ids", op_ids}, {"tool_number", number},
                {"tree", tree_of(s.job)}};
}

json cam_bend_plan(const json& params) {
    try {
        if (!params.contains("flat")) throw std::invalid_argument("flat is required");
        return sheet::bend_plan(sheet::FlatBlank::from_json(params["flat"]), params);
    } catch (const std::invalid_argument& e) {
        throw OpError("invalid_op", std::string("cam_bend_plan: ") + e.what());
    } catch (const json::exception& e) {
        throw OpError("invalid_op", std::string("cam_bend_plan: ") + e.what());
    }
}

bool force_release_cam_lock() {
    if (g_locked_by_me) { g_mtx.unlock(); g_locked_by_me = false; return true; }
    return false;
}

}  // namespace cam
}  // namespace chudware
