// SolidWorks / Parasolid / Siemens NX source resolution — see sldprt_native.h.
#include "doc/sldprt_native.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <sstream>

#include "doc/formats.h"
#include "doc/op_error.h"
#include "util/platform_paths.h"
#include "util/subprocess.h"

namespace chudware::doc {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

#ifdef _WIN32
constexpr const char* kExeSuffix = ".exe";
constexpr char kPathSep = ';';
#else
constexpr const char* kExeSuffix = "";
constexpr char kPathSep = ':';
#endif

std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

std::string lower_ext(const std::string& path) {
    std::string e = fs::u8path(path).extension().u8string();
    for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

bool is_file(const fs::path& p) {
    std::error_code ec;
    return !p.empty() && fs::is_regular_file(p, ec);
}

fs::path exe_dir() {
    const std::string exe = platform::executablePath();
    return exe.empty() ? fs::path() : fs::u8path(exe).parent_path();
}

fs::path find_on_path(const std::string& name) {
    const std::string dirs = env_or_empty("PATH");
    const std::string exe = name + kExeSuffix;
    std::size_t start = 0;
    while (start <= dirs.size()) {
        std::size_t end = dirs.find(kPathSep, start);
        if (end == std::string::npos) end = dirs.size();
        if (end > start) {
            const fs::path candidate = fs::u8path(dirs.substr(start, end - start)) / exe;
            if (is_file(candidate)) return candidate;
        }
        start = end + 1;
    }
    return {};
}

// A JavaScript runtime that can run the converter. omp is a compiled Bun binary that behaves as
// the Bun CLI when BUN_BE_BUN=1, so the user's Copilot runtime doubles as this one.
struct JsRuntime {
    fs::path exe;
    bool bun_be_bun = false;
};

// Where omp's own installer puts it (services/agent/omp_runtime.py official_path): Chudware does
// not ship omp, it uses the user's official install.
fs::path official_omp() {
    const std::string omp = std::string("omp") + kExeSuffix;
    if (const std::string dir = env_or_empty("PI_INSTALL_DIR"); !dir.empty())
        return fs::u8path(dir) / omp;
#ifdef _WIN32
    if (const std::string local = env_or_empty("LOCALAPPDATA"); !local.empty())
        return fs::u8path(local) / "omp" / omp;
#else
    if (const std::string home = env_or_empty("HOME"); !home.empty())
        return fs::u8path(home) / ".local" / "bin" / omp;
#endif
    return {};
}

std::optional<JsRuntime> find_runtime() {
    if (const std::string v = env_or_empty("CHUDWARE_JS_RUNTIME"); !v.empty())
        return is_file(fs::u8path(v)) ? std::optional<JsRuntime>({fs::u8path(v), false})
                                      : std::nullopt;
    if (const std::string v = env_or_empty("CHUDWARE_OMP_BIN"); !v.empty() && is_file(fs::u8path(v)))
        return JsRuntime{fs::u8path(v), true};
    if (const fs::path omp = official_omp(); !omp.empty() && is_file(omp)) return JsRuntime{omp, true};
    if (fs::path p = find_on_path("node"); !p.empty()) return JsRuntime{p, false};
    if (fs::path p = find_on_path("bun"); !p.empty()) return JsRuntime{p, false};
    if (fs::path p = find_on_path("omp"); !p.empty()) return JsRuntime{p, true};
    return std::nullopt;
}

// The converter driver: CHUDWARE_SLDPRT_ROOT, the payload's sldprt/ beside the executable, or the
// developer checkout's extern/sldprt.
fs::path find_driver() {
    std::vector<fs::path> roots;
    if (const std::string v = env_or_empty("CHUDWARE_SLDPRT_ROOT"); !v.empty())
        roots.push_back(fs::u8path(v));
    if (const fs::path dir = exe_dir(); !dir.empty()) roots.push_back(dir / "sldprt");
    if (const fs::path src = platform::developerSourceRoot(); !src.empty())
        roots.push_back(src / "extern" / "sldprt");
    for (const fs::path& r : roots)
        if (is_file(r / "chudware_driver.js")) return r / "chudware_driver.js";
    return {};
}

// An NX .prt may be an assembly whose every part converts in the same run, hence its longer
// default.
std::chrono::milliseconds converter_timeout(bool nx) {
    const std::string v = env_or_empty("CHUDWARE_SLDPRT_TIMEOUT_S");
    long s = nx ? 1800 : 300;
    if (!v.empty()) {
        try { s = std::stol(v); } catch (...) {}
    }
    return std::chrono::milliseconds(std::max(1L, s) * 1000L);
}

fs::path fresh_output(const std::string& stem) {
    std::random_device rd;
    const auto nonce = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                       "-" + std::to_string(rd());
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / ("chudware-sldprt-" + nonce);
    fs::create_directories(dir, ec);
    if (ec)
        throw OpError("import_failed", "could not create a temporary directory for the STEP "
                                       "conversion: " + ec.message());
    return dir / (stem + ".step");
}

// The driver prints one JSON line; stderr is merged into the same stream, so take the last line
// that parses as an object.
std::optional<json> last_json_line(const std::string& output) {
    std::istringstream in(output);
    std::string line;
    std::optional<json> found;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() != '{') continue;
        json j = json::parse(line, nullptr, /*allow_exceptions=*/false);
        if (j.is_object()) found = std::move(j);
    }
    return found;
}

std::string tail(const std::string& s, std::size_t n = 400) {
    return s.size() <= n ? s : "…" + s.substr(s.size() - n);
}

}  // namespace

std::string sldprt_native_unavailable_reason() {
    if (!find_runtime())
        return "no JavaScript runtime for the native SolidWorks reader (looked for "
               "CHUDWARE_JS_RUNTIME, CHUDWARE_OMP_BIN, omp beside Chudware, and node/bun/omp on "
               "PATH)";
    if (find_driver().empty())
        return "the native SolidWorks reader (sldprt/chudware_driver.js) is not installed beside "
               "Chudware; set CHUDWARE_SLDPRT_ROOT";
    return {};
}

json sldprt_native_export_step(const std::string& src_path) {
    const std::optional<JsRuntime> rt = find_runtime();
    const fs::path driver = find_driver();
    if (!rt || driver.empty())
        throw OpError("import_failed", sldprt_native_unavailable_reason(), {{"path", src_path}});
    const fs::path out = fresh_output(fs::u8path(src_path).stem().u8string());

    util::ProcessOptions opts;
    opts.timeout = converter_timeout(is_nx_part_file(src_path));
    if (rt->bun_be_bun) opts.env["BUN_BE_BUN"] = "1";
    // The runtime reads its settings from the folder it starts in; that must not be the one
    // the opened file came in.
    opts.cwd = driver.parent_path().u8string();
    std::vector<std::string> argv = {rt->exe.u8string(), driver.u8string(), src_path,
                                     out.u8string()};
    // A part also gets its feature provenance (face -> SolidWorks feature ids, KeyWords), which
    // the services-side feature-tree reader uses; an NX part its feature hints (NX feature types,
    // face -> NX feature tags, chamfer setbacks) for feature recognition; a Parasolid file none.
    const bool part = lower_ext(src_path) == ".sldprt" || is_nx_part_file(src_path);
    fs::path prov = out;
    prov.replace_extension(".provenance.json");
    if (part) {
        argv.push_back("--provenance");
        argv.push_back(prov.u8string());
    }
    const util::ProcessResult r = util::run_process(argv, opts);
    const json detail = {{"path", src_path}, {"runtime", rt->exe.u8string()}};
    const std::string reader =
        lower_ext(src_path) == ".prt" ? "native NX reader" : "native SolidWorks reader";
    if (!r.error.empty())
        throw OpError("import_failed", reader + " could not start: " + r.error, detail);
    if (r.timed_out)
        throw OpError("import_failed",
                      reader + " timed out after " +
                          std::to_string(opts.timeout.count() / 1000) +
                          " s (raise CHUDWARE_SLDPRT_TIMEOUT_S)",
                      detail);
    const std::optional<json> res = last_json_line(r.output);
    if (!res)
        throw OpError("import_failed",
                      reader + " returned no result (exit " +
                          std::to_string(r.exit_code) + "): " + tail(r.output),
                      detail);
    // An NX assembly writes its component STEP files beside `out` and returns a manifest of
    // them instead of writing `out` itself.
    const bool manifest = res->value("format", std::string()) == "nx_assembly";
    if (!res->value("ok", false) || r.exit_code != 0 || (!manifest && !is_file(out)))
        throw OpError("import_failed",
                      reader + ": " + res->value("error", std::string("failed")), detail);
    json result = *res;
    if (!manifest) result["step"] = out.u8string();
    else result["manifest_dir"] = out.parent_path().u8string();
    return result;
}

SolidWorksSource resolve_solidworks_source(const std::string& path, const std::string& fmt) {
    SolidWorksSource src;
    const bool parasolid = fmt == "x_t" || fmt == "x_b";
    if (fmt == "sldprt" || parasolid) {
        try {
            json r = sldprt_native_export_step(path);
            src.path = r.at("step").get<std::string>();
            src.format = "step";
            src.fidelity = "exact_native_brep";
            src.provenance = {{"reader", "sldprt (vendored)"}};
            if (r.contains("saved") && r["saved"].is_object()) src.provenance["saved"] = r["saved"];
            if (r.contains("provenance") && r["provenance"].is_string())
                src.provenance["feature_provenance"] = r["provenance"];
            if (r.contains("provenance_error") && r["provenance_error"].is_string())
                src.provenance["feature_provenance_error"] = r["provenance_error"];
            if (r.contains("report") && r["report"].is_object()) {
                const json& rep = r["report"];
                for (const char* k : {"uncertaintyMM", "faces", "bodies", "surfaces"})
                    if (rep.contains(k)) src.provenance[k] = rep[k];
            }
            return src;
        } catch (const OpError& e) {
            src.notes.push_back(std::string("native exact B-rep reader: ") + e.what());
        }
    }
    if (solidworks_available()) {
        try {
            src.path = sw_export_step(path);
            src.format = "step";
            src.fidelity = "solidworks_com_step";
            return src;
        } catch (const OpError& e) {
            src.notes.push_back(std::string("SolidWorks COM: ") + e.what());
        }
    } else {
        src.notes.push_back("SolidWorks COM: SolidWorks is not installed on this machine");
    }
    if (parasolid) {
        std::string why;
        for (const std::string& n : src.notes) why += (why.empty() ? "" : "; ") + n;
        throw OpError("import_failed", "Parasolid import failed — " + why, {{"path", path}});
    }
    src.path = path;
    src.format = fmt;
    src.fidelity = "saved_display_tessellation";
    return src;
}

// ------------------------------------------------------------------------- Siemens NX (.prt)

bool is_nx_part_file(const std::string& path) {
    std::ifstream in(fs::u8path(path), std::ios::binary);
    char magic[8] = {};
    if (!in.read(magic, sizeof magic)) return false;
    const std::string m(magic, sizeof magic);
    // NX 8+ SPLMSSTR, or the OLE2 compound file of Unigraphics and NX 1-7 (the reader checks
    // that it holds a UG_PART stream, which other OLE2 files do not).
    return m == "SPLMSSTR" || m == std::string("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8);
}

namespace {

// An NX Open Python journal. run_journal passes "-args" through as sys.argv[1:]:
//   export <src.prt> <out.step>   AP242 STEP of the part or assembly, read straight from the file
//   import <in.step> <out.prt>    a new millimetre part holding the STEP's bodies, saved
constexpr const char* kNxJournal = R"PY(import sys
import NXOpen


def export_step(src, out):
    s = NXOpen.Session.GetSession()
    sc = s.DexManager.CreateStepCreator()
    try:
        sc.ExportAs = NXOpen.StepCreator.ExportAsOption.Ap242
        sc.ExportFrom = NXOpen.StepCreator.ExportFromOption.ExistingPart
        sc.InputFile = src
        sc.OutputFile = out
        sc.ObjectTypes.Solids = True
        sc.ObjectTypes.Surfaces = True
        sc.LayerMask = "1-256"
        sc.FileSaveFlag = False
        sc.ProcessHoldFlag = True
        sc.Commit()
    finally:
        sc.Destroy()


def import_step(src, out):
    s = NXOpen.Session.GetSession()
    part = s.Parts.NewDisplay(out, NXOpen.Part.Units.Millimeters)
    imp = s.DexManager.CreateStep242Importer()
    try:
        imp.InputFile = src
        imp.ImportTo = NXOpen.Step242Importer.ImportToOption.WorkPart
        imp.ObjectTypes.Solids = True
        imp.ObjectTypes.Surfaces = True
        imp.FileOpenFlag = False
        imp.ProcessHoldFlag = True
        imp.Commit()
    finally:
        imp.Destroy()
    part.Save(NXOpen.BasePart.SaveComponents.TrueValue, NXOpen.BasePart.CloseAfterSave.TrueValue)


mode, src, out = sys.argv[1:4]
(export_step if mode == "export" else import_step)(src, out)
print("CHUDWARE_NX_OK")
)PY";

std::vector<fs::path> nx_install_globs() {
    std::vector<fs::path> roots;
#ifdef _WIN32
    for (const char* var : {"ProgramW6432", "ProgramFiles"})
        if (const std::string v = env_or_empty(var); !v.empty())
            roots.push_back(fs::u8path(v) / "Siemens");
#else
    roots.push_back("/opt/Siemens");
    roots.push_back("/usr/Siemens");
#endif
    return roots;
}

fs::path nx_journal_exe() {
    const std::string exe = std::string("run_journal") + kExeSuffix;
    if (const std::string v = env_or_empty("CHUDWARE_NX_RUN_JOURNAL"); !v.empty())
        return is_file(fs::u8path(v)) ? fs::u8path(v) : fs::path();
    for (const char* var : {"UGII_BASE_DIR", "UGII_ROOT_DIR"}) {
        const std::string v = env_or_empty(var);
        if (v.empty()) continue;
        for (const fs::path& c : {fs::u8path(v) / "NXBIN" / exe, fs::u8path(v) / exe})
            if (is_file(c)) return c;
    }
    // <Siemens>/<NX release>/NXBIN/run_journal: the newest release folder name sorts last.
    std::vector<fs::path> found;
    for (const fs::path& root : nx_install_globs()) {
        std::error_code ec;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path c = it->path() / "NXBIN" / exe;
            if (is_file(c)) found.push_back(c);
        }
    }
    std::sort(found.begin(), found.end());
    return found.empty() ? fs::path() : found.back();
}

std::chrono::milliseconds nx_timeout() {
    const std::string v = env_or_empty("CHUDWARE_NX_TIMEOUT_S");
    long s = 600;
    if (!v.empty()) {
        try { s = std::stol(v); } catch (...) {}
    }
    return std::chrono::milliseconds(std::max(1L, s) * 1000L);
}

void run_nx_journal(const std::string& mode, const std::string& src, const std::string& out,
                    const char* code) {
    const fs::path exe = nx_journal_exe();
    if (exe.empty())
        throw OpError(code,
                      "Siemens NX is not installed on this machine (no run_journal found in "
                      "CHUDWARE_NX_RUN_JOURNAL, UGII_BASE_DIR or the Siemens install folders)",
                      {{"path", src}});
    const fs::path journal = fs::u8path(out).parent_path() / "chudware_nx_journal.py";
    {
        std::ofstream j(journal, std::ios::binary);
        j << kNxJournal;
        if (!j) throw OpError(code, "could not write the NX journal", {{"path", journal.u8string()}});
    }
    util::ProcessOptions opts;
    opts.timeout = nx_timeout();
    // run_journal needs the same environment as an interactive NX session; UGII_BASE_DIR is the
    // install root (the parent of NXBIN) when the caller did not set it.
    if (env_or_empty("UGII_BASE_DIR").empty() && exe.parent_path().filename() == "NXBIN")
        opts.env["UGII_BASE_DIR"] = exe.parent_path().parent_path().u8string();
    opts.cwd = exe.parent_path().u8string();
    const util::ProcessResult r = util::run_process(
        {exe.u8string(), journal.u8string(), "-args", mode, src, out}, opts);
    std::error_code ec;
    fs::remove(journal, ec);
    const json detail = {{"path", src}, {"run_journal", exe.u8string()}};
    if (!r.error.empty()) throw OpError(code, "NX run_journal could not start: " + r.error, detail);
    if (r.timed_out)
        throw OpError(code,
                      "NX run_journal timed out after " + std::to_string(opts.timeout.count() / 1000) +
                          " s (raise CHUDWARE_NX_TIMEOUT_S)",
                      detail);
    if (r.output.find("CHUDWARE_NX_OK") == std::string::npos || !is_file(fs::u8path(out)))
        throw OpError(code, "NX journal failed (exit " + std::to_string(r.exit_code) + "): " +
                                tail(r.output), detail);
}

}  // namespace

std::string nx_run_journal() { return nx_journal_exe().u8string(); }

std::string nx_export_step(const std::string& src_path) {
    const fs::path out = fresh_output(fs::u8path(src_path).stem().u8string());
    run_nx_journal("export", fs::absolute(fs::u8path(src_path)).u8string(), out.u8string(),
                   "import_failed");
    return out.u8string();
}

void nx_save_part_from_step(const std::string& step_path, const std::string& prt_path) {
    // NX refuses to create a part over an existing file; write beside it and move into place.
    const fs::path tmp = fresh_output(fs::u8path(prt_path).stem().u8string()).replace_extension(".prt");
    run_nx_journal("import", fs::absolute(fs::u8path(step_path)).u8string(), tmp.u8string(),
                   "export_failed");
    std::error_code ec;
    fs::remove(fs::u8path(prt_path), ec);
    fs::rename(tmp, fs::u8path(prt_path), ec);
    if (ec) {
        ec.clear();
        fs::copy_file(tmp, fs::u8path(prt_path), fs::copy_options::overwrite_existing, ec);
        if (ec)
            throw OpError("export_failed", "could not move the NX part into place: " + ec.message(),
                          {{"path", prt_path}});
    }
}

SolidWorksSource resolve_nx_source(const std::string& path) {
    if (!is_nx_part_file(path))
        throw OpError("import_failed",
                      "not a Siemens NX part file (no SPLMSSTR or OLE2 signature). A "
                      "Creo/Pro/ENGINEER .prt is not read here: export STEP (.step) from it instead",
                      {{"path", path}, {"format", "nx"}});
    SolidWorksSource src;
    try {
        json r = sldprt_native_export_step(path);
        src.fidelity = "exact_native_brep";
        src.provenance = {{"reader", "chudware_nx (vendored sldprt Parasolid reader)"}};
        if (r.value("format", std::string()) == "nx_assembly") {
            const fs::path manifest = fs::u8path(r.at("manifest_dir").get<std::string>()) /
                                      "nx_assembly.json";
            std::ofstream m(manifest, std::ios::binary);
            m << r.dump();
            if (!m) throw OpError("import_failed", "could not write the NX assembly manifest");
            src.path = manifest.u8string();
            src.format = "nx_assembly";
            src.provenance["units_assumed"] = r.value("units_assumed", std::string("mm"));
            src.provenance["components"] = r.at("components").size();
            for (const char* k : {"missing", "failed"})
                if (r.contains(k) && !r[k].empty()) src.provenance[k] = r[k];
            if (r.contains("missing") && !r["missing"].empty())
                src.notes.push_back("NX assembly: component part files not found: " +
                                    r["missing"].dump());
            if (r.contains("failed") && !r["failed"].empty())
                src.notes.push_back("NX assembly: component parts not read: " + r["failed"].dump());
        } else {
            src.path = r.at("step").get<std::string>();
            src.format = "step";
            if (r.contains("report") && r["report"].is_object())
                for (const char* k : {"uncertaintyMM", "faces", "bodies", "surfaces"})
                    if (r["report"].contains(k)) src.provenance[k] = r["report"][k];
            if (r.contains("nx")) src.provenance["nx"] = r["nx"];
            if (r.contains("provenance") && r["provenance"].is_string())
                src.provenance["feature_hints"] = r["provenance"];
            if (r.contains("provenance_error") && r["provenance_error"].is_string())
                src.provenance["feature_hints_error"] = r["provenance_error"];
            // An assembly copied without its component files: its own cached solids were read.
            if (r.contains("nx") && r["nx"].contains("assembly_fallback")) {
                src.notes.push_back("NX assembly: " + r["nx"]["assembly_fallback"].get<std::string>());
                if (r.contains("missing") && !r["missing"].empty()) src.provenance["missing"] = r["missing"];
            }
        }
        return src;
    } catch (const OpError& e) {
        src.notes.push_back(std::string("native NX reader: ") + e.what());
    }
    if (!nx_run_journal().empty()) {
        try {
            src.path = nx_export_step(path);
            src.format = "step";
            src.fidelity = "nx_journal_step";
            return src;
        } catch (const OpError& e) {
            src.notes.push_back(std::string("Siemens NX: ") + e.what());
        }
    } else {
        src.notes.push_back("Siemens NX: NX is not installed on this machine");
    }
    std::string why;
    for (const std::string& n : src.notes) why += (why.empty() ? "" : "; ") + n;
    throw OpError("import_failed", "NX part import failed — " + why, {{"path", path}});
}

}  // namespace chudware::doc
