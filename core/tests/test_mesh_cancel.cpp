// A cancel request must stop a study while its mesh is still being built: every study type and
// the mesh-only call, through the same C entry point the app uses. That call also gives the mesh of a study.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "api/libchudware.h"

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRep_Builder.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <STEPControl_Writer.hxx>
#include <TopoDS_Compound.hxx>
#include <gp_Ax1.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <random>
#include <string>
#include <thread>

using nlohmann::json;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

constexpr double kPi = 3.14159265358979323846;

json call(const char* method, const json& params) {
    char* raw = nullptr;
    chudware_call(method, params.dump().c_str(), &raw);
    json out = raw ? json::parse(raw) : json();
    chudware_free(raw);
    return out;
}

// Turned about all three axes. The mesher turns the part back as far as its faces allow.
gp_Trsf turned() {
    gp_Trsf t;
    for (const auto& [dir, deg] : {std::pair{gp_Dir(0, 0, 1), 50.0}, {gp_Dir(0, 1, 0), 35.0},
                                   {gp_Dir(1, 0, 0), 20.0}}) {
        gp_Trsf r;
        r.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), dir), deg * kPi / 180.0);
        t = r * t;
    }
    return t;
}

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() /
               ("chudware_mesh_cancel_" + std::to_string(std::random_device{}()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::string write_step(const TopoDS_Shape& shape, const fs::path& path) {
    STEPControl_Writer writer;
    REQUIRE(writer.Transfer(BRepBuilderAPI_Transform(shape, turned()).Shape(),
                            STEPControl_AsIs) == IFSelect_RetDone);
    REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
    return path.string();
}

// One wall leans against the other in two directions, so that the mesher's grid can follow only
// one of them and the graded fill has work to do at the other.
TopoDS_Shape l_section(double wall) {
    gp_Trsf sideways, forward;
    sideways.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1)), 33.0 * kPi / 180.0);
    forward.SetRotation(gp_Ax1(gp_Pnt(0, 0, 30), gp_Dir(1, 0, 0)), 21.0 * kPi / 180.0);
    const TopoDS_Shape leaning =
        BRepBuilderAPI_Transform(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), wall, 40, 60).Shape(),
                                 forward * sideways)
            .Shape();
    return BRepAlgoAPI_Fuse(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 40, wall, 60).Shape(), leaning)
        .Shape();
}

// Two blocks 0.05 mm apart, for the study that keeps its bodies separate.
TopoDS_Shape two_blocks() {
    BRep_Builder builder;
    TopoDS_Compound both;
    builder.MakeCompound(both);
    builder.Add(both, BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 40, 20, 30).Shape());
    builder.Add(both, BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 30.05), 40, 20, 29.95).Shape());
    return both;
}

json vec(gp_Pnt p) { return {p.X(), p.Y(), p.Z()}; }

// The end face at height z of the part, as a face selector.
json end_face(double z) {
    const gp_Trsf t = turned();
    json points = json::array();
    for (int i = 0; i <= 20; ++i)
        for (int j = 0; j <= 20; ++j) points.push_back(vec(gp_Pnt(2.0 * i, 2.0 * j, z).Transformed(t)));
    const gp_Dir n = gp_Dir(0, 0, z > 0 ? 1 : -1).Transformed(t);
    return {{"points", points},
            {"tol_mm", 3.0},
            {"face_normal", {n.X(), n.Y(), n.Z()}},
            {"perp_tol_mm", 0.05}};
}

struct Study {
    std::string name;
    const char* method;
    json params;
};

std::vector<Study> studies(const TempDir& dir) {
    const std::string part = write_step(l_section(15.0), dir.path / "l.step");
    const std::string pair = write_step(two_blocks(), dir.path / "pair.step");
    const gp_Dir down = gp_Dir(0, 0, -1).Transformed(turned());
    const json push = {100.0 * down.X(), 100.0 * down.Y(), 100.0 * down.Z()};
    json base = {{"step_path", part},
                 {"fineness", 0.0},
                 {"material",
                  {{"E_mpa", 200000.0}, {"nu", 0.3}, {"density_g_cm3", 7.85}, {"k_w_mk", 50.0},
                   {"yield_mpa", 250.0}, {"name", "steel"}}},
                 {"fixtures", json::array({end_face(0.0)})},
                 {"loads", json::array({{{"faces", end_face(60.0)}, {"type", "force"},
                                         {"vector", push}, {"label", "Push"}}})}};
    const auto with = [&](json extra) {
        json study = base;
        study.update(extra);
        return json{{"study", study}};
    };
    json thermal = base;
    thermal["fixtures"] = json::array({end_face(0.0), end_face(60.0)});
    thermal["fixtures"][0]["temp_c"] = 20.0;
    thermal["fixtures"][1]["temp_c"] = 80.0;
    thermal.erase("loads");
    std::vector<Study> all{{"mesh only", "sim_mesh", {{"step_path", part}, {"fineness", 0.0}}},
            {"static", "sim_run_static", with(json::object())},
            {"contact", "sim_run_static",
             // The coarsest mesh of these turned blocks has dents at the joint, and contact
             // refuses it.
             with({{"step_path", pair}, {"fineness", 0.2},
                   {"contact", {{"enabled", true}, {"max_gap_mm", 0.2}}}})},
            {"adaptive", "sim_run_adaptive", with({{"adapt", {{"max_passes", 1}}}})},
            {"modal", "sim_run_modal", with(json::object())},
            {"buckling", "sim_run_buckling", with(json::object())},
            {"thermal", "sim_run_thermal", {{"study", thermal}}},
            {"fatigue", "sim_run_fatigue", with({{"fatigue", {{"ultimate_mpa", 400.0}}}})},
            {"topology", "sim_run_topology",
             with({{"type", "topology"}, {"mesh_order", 1},
                   {"fixtures", json::array({{{"faces", end_face(0.0)}}})},
                   {"topology", {{"physics", "structural"}, {"method", "simp"},
                                 {"volume_fraction", 0.5}, {"max_iterations", 2},
                                 {"result_dir", (dir.path / "runs").string()}}}})}};
    // This stocky part buckles far above the default limit of the search.
    for (Study& study : all)
        if (study.name == "buckling") study.params["max_load_factor"] = 1e8;
    // A size of its own for each, so that none finds the mesh of another in the cache.
    double fineness = 0.0;
    for (Study& study : all) {
        json& options = study.params.contains("study") ? study.params["study"] : study.params;
        options["fineness"] = options.value("fineness", 0.0) + (fineness += 0.01);
    }
    return all;
}

json with_job(const Study& study, const std::string& job) {
    json params = study.params;
    (params.contains("study") ? params["study"] : params)["job_id"] = job;
    return params;
}

// Cancels the job when the mesher reports its first step and counts the steps that follow.
struct CancelAtFirstStep {
    std::string job;
    int steps = 0;
    static void on_event(const char* text, void* self) {
        auto& me = *static_cast<CancelAtFirstStep*>(self);
        const json event = json::parse(text);
        if (event.value("phase", "") != "mesh_background_probe" || !event.contains("probe")) return;
        if (me.steps++ == 0) {
            // From another thread, as the app does it.
            json reply;
            std::thread([&] { reply = call("sim_cancel", {{"job_id", me.job}}); }).join();
            CHECK(reply.value("cancelled", false));
        }
    }
};

}  // namespace

TEST_CASE("a cancelled study stops at the mesher's next step, and the next run is whole") {
    const TempDir dir;
    for (const Study& study : studies(dir)) {
        CAPTURE(study.name);
        CancelAtFirstStep cancel{"cancel-" + study.name};
        chudware_set_event_sink(CancelAtFirstStep::on_event, &cancel);
        const json stopped = call(study.method, with_job(study, cancel.job));
        chudware_set_event_sink(nullptr, nullptr);
        CHECK_FALSE(stopped.value("ok", true));
        const std::string error = stopped.value("error", "");
        CAPTURE(error);
        CHECK(error.find("cancelled") != std::string::npos);
        CHECK(error.find("failed") == std::string::npos);
        CHECK(cancel.steps == 1);

        const json again = call(study.method, study.params);
        CHECK_MESSAGE(again.value("ok", false), again.value("error", ""));
    }
}

TEST_CASE("a cancelled mesh is not kept for the next run") {
    const TempDir dir;
    const std::string part = write_step(l_section(15.0), dir.path / "l.step");
    const std::string moved = write_step(
        BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 30, 20, 10).Shape(), dir.path / "other.step");
    const auto mesh = [&](const std::string& path) {
        return call("sim_mesh", {{"step_path", path}, {"fineness", 0.0}});
    };
    CancelAtFirstStep cancel{"cancel-cache"};
    chudware_set_event_sink(CancelAtFirstStep::on_event, &cancel);
    CHECK_FALSE(call("sim_mesh", {{"step_path", part}, {"fineness", 0.0}, {"job_id", cancel.job}})
                    .value("ok", true));
    chudware_set_event_sink(nullptr, nullptr);
    const json first = mesh(part);
    REQUIRE(first.value("ok", false));
    CHECK(first["n_elems"].get<int>() > 100);
    REQUIRE(mesh(moved).value("ok", false));
    CHECK(mesh(part)["tets"] == first["tets"]);
}

// The first case stops at a phase change. Most of a long fill is spent inside one phase, where
// the mesher only looks up every few seconds. At this size the part takes over a minute, many
// times the wait below, so a faster mesher or machine does not finish before it is cancelled.
TEST_CASE("a cancel during a long fill is answered within seconds") {
    const TempDir dir;
    const std::string part = write_step(l_section(5.0), dir.path / "l.step");
    auto run = std::async(std::launch::async, [&] {
        return call("sim_mesh", {{"step_path", part}, {"target_size_mm", 0.7}, {"job_id", "cancel-long"}});
    });
    std::this_thread::sleep_for(std::chrono::seconds(3));
    REQUIRE(run.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
    const auto asked = Clock::now();
    CHECK(call("sim_cancel", {{"job_id", "cancel-long"}}).value("cancelled", false));
    const json stopped = run.get();
    const double seconds = std::chrono::duration<double>(Clock::now() - asked).count();
    CAPTURE(stopped.value("error", ""));
    CHECK(stopped.value("error", "") == "sim_mesh: cancelled");
    MESSAGE("stopped after " << seconds << " s");
    CHECK(seconds < 15.0);
}

// The surface with the colours is built on the mesh of the study, made once more. Without the smaller elements beside inner
// corners it had other nodes, and the result came without colours.
TEST_CASE("every study of a part with a sharp inner corner brings its coloured surface") {
    const TempDir dir;
    for (Study& study : studies(dir)) {
        if (study.name != "static" && study.name != "modal" && study.name != "buckling" && study.name != "thermal" &&
            study.name != "fatigue" && study.name != "adaptive")
            continue;
        INFO(study.name);
        const json out = call(study.method, study.params);
        INFO(out.value("error", std::string()));
        REQUIRE(out.value("ok", false));
        CHECK_MESSAGE(out.contains("overlay_aicm"), out["solver_notes"].dump());
    }
}

TEST_CASE("the shapes of a modal study go into a file instead of the reply") {
    const TempDir dir;
    for (Study& study : studies(dir)) {
        if (study.name != "modal") continue;
        study.params["study"]["base_motion"] = {{"axes", {{0, 0, 1}, {1, 0, 0}}}, {"accel_g", 1.0}, {"sweep_hz", {20.0, 5000.0}}};
        const json inline_ = call(study.method, study.params);
        REQUIRE_MESSAGE(inline_.value("ok", false), inline_.value("error", std::string()));
        const auto file = dir.path / "part.shapes";
        study.params["shapes_path"] = file.string();
        const json out = call(study.method, study.params);
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", std::string()));
        CHECK(out["shapes_path"] == study.params["shapes_path"]);
        for (const char* key : {"mode_shapes", "steady_shape", "more_steady_shapes"}) {
            CHECK(inline_.contains(key));
            CHECK_FALSE(out.contains(key));
        }
        CHECK(out.contains("overlay_aicm"));
        std::vector<double> expected = inline_["mode_shapes"].get<std::vector<double>>();
        for (const json* shape : {&inline_["steady_shape"], &inline_["more_steady_shapes"][0]})
            for (const json& x : *shape) expected.push_back(x.get<double>());
        std::vector<double> read(expected.size());
        REQUIRE(std::filesystem::file_size(file) == expected.size() * sizeof(double));
        std::ifstream(file, std::ios::binary).read(reinterpret_cast<char*>(read.data()), static_cast<std::streamsize>(read.size() * sizeof(double)));
        CHECK(read == expected);
        study.params["shapes_path"] = "";
        const json without = call(study.method, study.params);
        CHECK(without.value("ok", false));
        CHECK_FALSE(without.contains("mode_shapes"));
        study.params["shapes_path"] = (dir.path / "no such folder" / "part.shapes").string();
        CHECK(call(study.method, study.params).value("error", std::string()).find("could not be written") != std::string::npos);
    }
}

// The app shows this mesh before a run. One without the joints of the study has other nodes where the parts meet.
TEST_CASE("the mesh made for a study has the nodes that the study is solved on") {
    const TempDir dir;
    TopoDS_Compound plates;
    BRep_Builder builder;
    builder.MakeCompound(plates);
    const TopoDS_Shape hole = BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(20, 10, -1), gp_Dir(0, 0, 1)), 2.75, 22).Shape();
    for (const double z : {0.0, 10.0})
        builder.Add(plates, BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, z), 40, 20, 10).Shape(), hole).Shape());
    const std::string part = write_step(plates, dir.path / "plates.step");
    const auto at = [](double x, double y, double z) { return vec(gp_Pnt(x, y, z).Transformed(turned())); };
    const json bolted = {{"contact", {{"max_gap_mm", 0.05}}},
                         {"bolt_seat_elements", 2},
                         {"bolts", json::array({{{"head", at(20, 10, 20)}, {"nut", at(20, 10, 0)}, {"size", "M5"}, {"preload_n", 3000.0}}})}};
    const json welded = {{"welds", json::array({{{"path", {at(0, 0, 10), at(40, 0, 10)}}, {"type", "butt"}, {"depth_mm", 3.0}},
                                                {{"path", {at(0, 20, 10), at(40, 20, 10)}}, {"type", "butt"}, {"depth_mm", 3.0}}})}};
    const json size = {{"step_path", part}, {"target_size_mm", 8.0}, {"mesh_order", 2}};
    const auto nodes = [&](const json& joints, const char* purpose) {
        json params = size;
        params.update(joints);
        params["inner_corner_ratio"] = 4.0;
        params["for_study"] = purpose;
        const json mesh = call("sim_mesh", params);
        INFO(mesh.value("error", std::string()));
        REQUIRE(mesh.value("ok", false));
        return mesh["n_nodes"].get<int>();
    };
    const auto solved = [&](const char* method, const json& joints) {
        const json steel = {{"E_mpa", 200000.0}, {"nu", 0.3}, {"density_g_cm3", 7.85}, {"yield_mpa", 250.0}, {"name", "steel"}};
        json study = size;
        study.update({{"material", steel},
                      {"fixtures", json::array({end_face(0.0)})},
                      {"loads", json::array({{{"faces", end_face(20.0)}, {"type", "force"}, {"vector", {0.0, 100.0, 0.0}}}})}});
        study.update(joints);
        const json out = call(method, {{"study", study}});
        INFO(out.value("error", std::string()));
        REQUIRE(out.value("ok", false));
        CHECK(out.contains("overlay_aicm"));  // the coloured surface, drawn on the same nodes
        return out["n_nodes"].get<int>();
    };
    const int alone = nodes(json::object(), "");
    MESSAGE("nodes with the plates in one piece: " << alone);
    for (const auto& [name, method, purpose, joints] :
         {std::tuple{"bolted", "sim_run_static", "static", bolted},
          {"glued", "sim_run_static", "static", json{{"interfaces", {{"default", "bonded"}}}}},
          {"welded", "sim_run_modal", "vibration", welded}}) {
        INFO(std::string(name));
        const int shown = nodes(joints, purpose);
        MESSAGE("nodes with the plates " << std::string(name) << ": " << shown);
        CHECK(shown == solved(method, joints));
        CHECK(shown > alone);
    }
}
