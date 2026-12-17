#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "cam/audit.h"
#include "cam/op_common.h"
#include "cam/cut/process.h"
#include "cam/session.h"
#include "cam/post.h"
#include "cam/stock_sim.h"
#include "cam/turn/plan.h"
#include "cam/turn/process.h"

#ifndef CHUDWARE_MFG_FIXTURES
#define CHUDWARE_MFG_FIXTURES "testdata/fixtures/mfg"
#endif

using namespace chudware::cam;

namespace {

json read_json(const std::string& relative) {
    std::ifstream input(std::string(CHUDWARE_MFG_FIXTURES) + "/" + relative);
    REQUIRE(input.good());
    return json::parse(input);
}

std::string read_text(const std::string& relative) {
    std::ifstream input(std::string(CHUDWARE_MFG_FIXTURES) + "/" + relative);
    REQUIRE(input.good());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::vector<cut::PlasmaEvent> read_plasma(const std::string& relative) {
    std::ifstream input(std::string(CHUDWARE_MFG_FIXTURES) + "/" + relative);
    REQUIRE(input.good());
    std::vector<cut::PlasmaEvent> events;
    std::string line;
    while (std::getline(input, line)) {
        const json row = json::parse(line);
        const auto kind = cut::plasma_event_from_string(row.at("event").get<std::string>());
        REQUIRE(kind.has_value());
        events.push_back({*kind, row.value("state", "unknown") == "ok"});
    }
    return events;
}

ToolLibrary one_turn_tool() {
    Tool tool;
    tool.number = 1;
    tool.name = "OD CNMG";
    tool.type = ToolType::TurningGeneral;
    tool.diameter = 12;
    return ToolLibrary{{tool}};
}

}  // namespace

TEST_CASE("turning uses radius internally and explicit diameter or radius NC semantics") {
    const json part = read_json("turn/constructed_part.json");
    const double radius = part.at("profile_radius_mm").at(1).at(1).get<double>();
    CHECK(turn::program_x(radius, turn::XMode::Diameter) == doctest::Approx(24.0));
    CHECK(turn::program_x(radius, turn::XMode::Radius) == doctest::Approx(12.0));
    CHECK(turn::internal_radius(24.0, turn::XMode::Diameter) == doctest::Approx(radius));

    Machine machine;
    machine.kind = MachineKind::Lathe;
    machine.travel = {80, 0, 300};
    turn::Process process;
    process.feed_mode = turn::FeedMode::PerRevolution;
    process.feed_mm_rev = 0.2;
    process.spindle_mode = turn::SpindleMode::ConstantSurfaceSpeed;
    process.css_m_min = 150;
    process.max_rpm = 3000;
    process.workholding = {true, turn::WorkholdingKind::ThreeJawChuck, 18, 5, 12, 1};
    process.tool = {turn::ToolOrientation::ExternalRight, 0.4, 12.0};
    CHECK(turn::validate(machine, WCS{}, process).ok);
    CHECK(turn::minimum_safe_z(process.workholding) == doctest::Approx(18.0));
    process.internal_cut = true;
    const auto orientation = turn::validate(machine, WCS{}, process);
    CHECK_FALSE(orientation.ok);
    CHECK(orientation.reason == "turn_tool_orientation_incompatible");
    process.internal_cut = false;
    CHECK(turn::rpm_at_radius(process, 10) == doctest::Approx(2387.324).epsilon(0.001));
}

TEST_CASE("lathe post emits G18, feed per rev, CSS, diameter X, G76, and shared M5 footer") {
    Setup setup;
    setup.id = "turn-setup";
    setup.name = "Turn fixture";
    setup.machine.kind = MachineKind::Lathe;
    setup.machine.name = "Offline XZ lathe";
    setup.machine.travel = {80, 0, 300};
    setup.stock.type = StockType::Cylinder;
    setup.stock.radius = 20;
    setup.stock.height = 40;
    setup.stock.base = {0, 0, -40};

    Operation finish;
    finish.id = "finish";
    finish.type = OpType::TurnFinish;
    finish.tool_number = 1;
    finish.surface_speed_mode = "css";
    finish.css = 150;
    finish.max_turn_rpm = 3000;
    finish.extra = {{"feed_mode", "per_rev"}};
    setup.operations.push_back(finish);

    Toolpath finish_path;
    finish_path.op_id = finish.id;
    finish_path.tool_number = 1;
    finish_path.moves = {
        {MoveKind::Rapid, {15, 0, 0}, false, {}, 0, 1200, 0},
        {MoveKind::Cut, {12, 0, -20}, false, {}, 240, 0, 0},
    };
    PostOptions lathe_options;
    lathe_options.overrides = {{"lathe", true}, {"css_clamp", ""}};
    PostResult posted = post_setup(
        setup, one_turn_tool(), "linuxcnc", {finish_path}, lathe_options);
    REQUIRE(posted.ok);
    CHECK(posted.gcode.find("G18") != std::string::npos);
    CHECK(posted.gcode.find("G7") != std::string::npos);
    CHECK(posted.gcode.find("G95") != std::string::npos);
    CHECK(posted.gcode.find("G96 S150 D3000") != std::string::npos);
    CHECK(posted.gcode.find("X24.000") != std::string::npos);
    CHECK(posted.gcode.find("F0.2") != std::string::npos);
    const size_t m5 = posted.gcode.rfind("M5");
    const size_t m30 = posted.gcode.rfind("M30");
    REQUIRE(m5 != std::string::npos);
    REQUIRE(m30 != std::string::npos);
    CHECK(m5 < m30);

    Operation thread;
    thread.id = "thread";
    thread.type = OpType::TurnThread;
    thread.tool_number = 1;
    thread.thread_pitch = 1.5;
    thread.thread_depth = 0.9;
    thread.infeed = 0.3;
    thread.finish_passes = 1;
    thread.heights.bottom = -22;
    thread.geometry = {{"profile", {{0.0, 10.0}, {-22.0, 10.0}}}};
    thread.extra = {{"feed_mode", "per_rev"}};
    setup.operations = {thread};
    Toolpath simulation_path;
    simulation_path.op_id = thread.id;
    simulation_path.tool_number = 1;
    simulation_path.moves = {
        {MoveKind::Rapid, {11, 0, 0}, false, {}, 0, 1000, 0},
        {MoveKind::Cut, {9.1, 0, -22}, false, {}, 1.5, 0, 0},
    };
    posted = post_setup(
        setup, one_turn_tool(), "linuxcnc", {simulation_path}, lathe_options);
    REQUIRE(posted.ok);
    // The cycle starts from the drive line (major radius + clearance, two leads before the
    // thread) and, under G7, LinuxCNC reads I/J/K as diameter values.
    CHECK(posted.gcode.find("G0 X22.000 Z3.000") != std::string::npos);
    CHECK(posted.gcode.find("G76 P1.5 Z-22.000 I-2.000 J0.600 R2 K1.800 H1") !=
          std::string::npos);
    CHECK(posted.gcode.find("G1 X18.200") == std::string::npos);
}

TEST_CASE("G95 converts internal mm/min feeds at post and audits mm/rev words") {
    Setup setup;
    setup.machine.kind = MachineKind::Lathe;
    setup.stock.type = StockType::Box;
    setup.stock.min = {0, 0, -10};
    setup.stock.max = {20, 10, 0};
    Operation op;
    op.id = "turn";
    op.type = OpType::TurnFinish;
    op.tool_number = 1;
    op.extra = {{"feed_mode", "per_rev"}};
    setup.operations.push_back(op);
    Job job;
    job.setups = {setup};
    job.tools = one_turn_tool();
    OpContext ctx;
    ctx.machine = setup.machine;
    ctx.tool = job.tools.tools.front();
    ctx.material_id = "aluminum";

    Operation automatic = resolved_op(op, ctx);
    REQUIRE(automatic.rpm > 0);
    Toolpath path;
    path.op_id = op.id;
    path.tool_number = 1;
    path.moves = {
        {MoveKind::Rapid, {15, 0, 0}, false, {}, 0, (int)std::lround(automatic.rpm), 0},
        {MoveKind::Cut, {12, 0, -2}, false, {}, automatic.feed, 0, 0},
    };
    PostOptions options;
    options.overrides = {{"lathe", true}};
    PostResult posted = post_setup(setup, job.tools, "linuxcnc", {path}, options);
    REQUIRE(posted.ok);
    json audit = audit_program(job, posted.gcode, "linuxcnc", setup.machine, {}, "cam_post");
    CHECK(audit["ok"] == true);
    Toolpath stopped = path;
    stopped.moves.front().spindle_rpm = 0;
    CHECK_FALSE(post_setup(setup, job.tools, "linuxcnc", {stopped}, options).ok);

    op.rpm = 1000;
    op.feed = 0.2; // explicit G95 feed in mm/rev
    CHECK(resolved_op(op, ctx).feed == doctest::Approx(200.0));
    const std::string bad = "G21\nG95\nS1000 M3\nF120\nG1 X12 Z-2\n";
    audit = audit_program(job, bad, "linuxcnc", setup.machine, {}, "supplied");
    CHECK(audit["ok"] == false);
    bool bad_per_rev = false;
    for (const auto& error : audit["errors"])
        bad_per_rev |= error.get<std::string>().find("G95 feed") != std::string::npos;
    CHECK(bad_per_rev);
    const std::string doc = cam_new(json{{"name", "lathe feeds"}}).at("doc_id").get<std::string>();
    cam_apply_ops(doc, -1, json::array({
        {{"op", "add_setup"}, {"setup", setup.to_json()}},
        {{"op", "add_tool"}, {"tool", job.tools.tools.front().to_json()}},
    }));
    json autofill = cam_feeds(doc, {{"tool_number", 1}});
    CHECK(autofill["feed_mode"] == "per_rev");
    CHECK(autofill["feed"].get<double>() == doctest::Approx(0.12));
    CHECK(cam_close(doc));
}

TEST_CASE("CAM consumers keep refused operation diagnostics after toolpath caching") {
    const std::string doc = cam_new(json{{"name", "incomplete"}}).at("doc_id").get<std::string>();
    const json setup = {{"id", "setup"}, {"name", "S"},
                        {"stock", {{"type", "box"}, {"min", {-20, -20, -5}},
                                   {"max", {20, 20, 0}}}}};
    const json face = {{"id", "face"}, {"type", "face"}, {"tool_number", 1},
                       {"heights", {{"top", 0}, {"bottom", -1}}}};
    const json no_regions = {{"id", "missing"}, {"type", "pocket2d"}, {"tool_number", 1}};
    const json inverted = {{"id", "inverted"}, {"type", "contour2d"}, {"tool_number", 1},
                           {"heights", {{"top", 0}, {"bottom", 2}}},
                           {"geometry", {{"contours", {{{0, 0}, {10, 0}, {10, 10}, {0, 10}}}}}}};
    cam_apply_ops(doc, -1, json::array({
        {{"op", "add_setup"}, {"setup", setup}},
        {{"op", "add_tool"}, {"tool", {{"number", 1}, {"diameter", 6}}}},
        {{"op", "add_operation"}, {"setup_id", "setup"}, {"operation", face}},
        {{"op", "add_operation"}, {"setup_id", "setup"}, {"operation", no_regions}},
        {{"op", "add_operation"}, {"setup_id", "setup"}, {"operation", inverted}},
    }));
    const json fresh_post = cam_post(doc, json::object());
    CHECK(fresh_post["incomplete"] == true);
    CHECK(fresh_post["warnings"].size() == 2);
    const json generated = cam_generate(doc, json::object());
    CHECK(generated["toolpaths"].size() == 1);
    CHECK(generated["warnings"].size() == 2);
    const json post = cam_post(doc, json::object());
    CHECK(post["incomplete"] == true);
    CHECK(post["warnings"].size() == 2);
    const json sim = cam_simulate(doc, json::object());
    REQUIRE(sim["results"].size() == 1);
    CHECK(sim["results"][0]["incomplete"] == true);
    CHECK(sim["results"][0]["warnings"].size() >= 2);
    const json sheet = cam_setup_sheet(doc, json::object());
    CHECK(sheet["incomplete"] == true);
    CHECK(sheet["warnings"].size() == 2);
    const json audit = cam_audit(doc, json::object());
    CHECK(audit["ok"] == false);
    CHECK(audit["errors"].size() >= 2);
    CHECK(cam_close(doc));
}

TEST_CASE("audit rejects spindle-off cutting but not head-based cutting") {
    Job job;
    Setup setup;
    setup.stock.type = StockType::Box;
    setup.stock.min = {0, 0, -5};
    setup.stock.max = {20, 20, 0};
    job.setups = {setup};
    const std::string gcode = "G21\nG94\nF100\nG0 X0 Y0 Z0\nG1 X10 Y0 Z-1\n";
    json result = audit_program(job, gcode, "grbl", setup.machine, {}, "supplied");
    CHECK(result["ok"] == false);
    bool spindle_off = false;
    for (const auto& error : result["errors"])
        spindle_off |= error.get<std::string>().find("spindle is off") != std::string::npos;
    CHECK(spindle_off);
    setup.machine.kind = MachineKind::Laser;
    job.setups.front().machine = setup.machine;
    result = audit_program(job, gcode, "marlin", setup.machine, {}, "supplied");
    CHECK(result["ok"] == true);
}

TEST_CASE("negative operation rpm is rejected instead of suppressing spindle start") {
    bool rejected = false;
    try {
        Operation::from_json({{"id", "negative"}, {"rpm", -1000}});
    } catch (const OpError& error) {
        rejected = error.code == "invalid_op" &&
                   std::string(error.what()).find("rpm") != std::string::npos;
    }
    CHECK(rejected);
}
TEST_CASE("threading produces bounded degressive pass geometry") {

    const json j = read_json("turn/constructed_part.json").at("thread");
    turn::ThreadSpec spec;
    spec.major_radius_mm = j.at("major_radius_mm");
    spec.z_start_mm = j.at("z_start_mm");
    spec.z_end_mm = j.at("z_end_mm");
    spec.pitch_mm = j.at("pitch_mm");
    spec.depth_mm = j.at("depth_mm");
    spec.first_infeed_mm = j.at("first_infeed_mm");
    spec.passes = j.at("passes");
    spec.spring_passes = j.at("spring_passes");
    turn::ValidationResult status;
    const auto passes = turn::generate_thread_passes(spec, &status);
    REQUIRE(status.ok);
    REQUIRE(passes.size() == 5);
    CHECK(passes.front().cut_radius_mm == doctest::Approx(9.7));
    CHECK(passes[1].cut_radius_mm < passes[0].cut_radius_mm);
    CHECK(passes[3].cut_radius_mm == doctest::Approx(9.1));
    CHECK(passes.back().spring);
    CHECK(passes.back().cut_radius_mm == doctest::Approx(9.1));
    for (const auto& pass : passes) {
        CHECK(pass.z_start_mm == doctest::Approx(-2));
        CHECK(pass.z_end_mm == doctest::Approx(-22));
        CHECK(pass.lead_mm == doctest::Approx(20));
    }
}

TEST_CASE("axisymmetric stock simulation carries remnant lineage") {
    Setup setup;
    setup.machine.kind = MachineKind::Lathe;
    setup.machine.travel = {80, 0, 300};
    setup.stock.type = StockType::Cylinder;
    setup.stock.radius = 20;
    setup.stock.height = 40;
    setup.stock.base = {0, 0, -40};
    setup.stock.lineage_id = "stock:turn-fixture-001";
    Toolpath path;
    path.tool_number = 1;
    path.moves = {
        {MoveKind::Rapid, {20, 0, 0}, false, {}, 0, 0, 0},
        {MoveKind::Cut, {15, 0, -40}, false, {}, 100, 0, 0},
    };
    const SimResult sim = simulate_setup(setup, one_turn_tool(), {path}, {}, SimOptions{1.0});
    REQUIRE(sim.ok);
    CHECK(sim.removed_volume_mm3 > 0);
    CHECK(sim.stock_lineage_in == "stock:turn-fixture-001");
    CHECK(sim.stock_lineage_out.rfind("stock:", 0) == 0);
    CHECK(sim.stock_lineage_out != sim.stock_lineage_in);
}

TEST_CASE("generic stock twin refuses cut heads instead of claiming process physics") {
    Setup setup;
    setup.machine.kind = MachineKind::Laser;
    setup.stock.type = StockType::Box;
    setup.stock.min = {0, 0, 0};
    setup.stock.max = {20, 10, 2};
    const SimResult sim = simulate_setup(setup, {}, {}, {}, SimOptions{1.0});
    CHECK_FALSE(sim.ok);
    CHECK(sim.error == "cut_process_physics_unmodelled_use_vector_fidelity_only");
}

TEST_CASE("laser vector post round-trips through independent parser") {
    const json fixture = read_json("cut/laser_path.json");
    cut::LaserProfile profile;
    const json p = fixture.at("profile");
    profile.power_fraction = p.at("power_fraction");
    profile.dynamic_power = p.at("dynamic_power");
    profile.kerf_mm = p.at("kerf_mm");
    profile.feed_mm_min = p.at("feed_mm_min");
    std::vector<Path2> paths;
    for (const auto& encoded_path : fixture.at("paths")) {
        Path2 path;
        for (const auto& point : encoded_path) path.push_back({point[0], point[1]});
        paths.push_back(path);
    }
    cut::Result status;
    const cut::VectorPlan plan = cut::plan_vector(paths, cut::Profile{profile}, &status);
    REQUIRE(status.ok);
    for (const auto& move : plan.moves)
        if (move.setpoint) CHECK(move.setpoint->channel == cut::PowerChannel::LaserFraction);
    const cut::PostResult posted = cut::post_laser_grbl(plan, profile);
    REQUIRE(posted.ok);
    CHECK(posted.nc == read_text("cut/laser_grbl_expected.nc"));
    const cut::ParseReport parsed = cut::parse_laser_grbl(posted.nc);
    REQUIRE(parsed.ok);
    CHECK_FALSE(parsed.power_on_during_traverse);
    REQUIRE(parsed.cut_path.size() == 5);
    CHECK(parsed.cut_path[0].x == doctest::Approx(0));
    CHECK(parsed.cut_path[1].x == doctest::Approx(20));
    CHECK(parsed.cut_path[2].y == doctest::Approx(10));
    CHECK(parsed.cut_path.back().x == doctest::Approx(0));
    CHECK(parsed.cut_path.back().y == doctest::Approx(0));
}

TEST_CASE("plasma replay models pierce, THC locks, and non-protective breakaway") {
    const auto nominal = cut::replay_plasma(read_plasma("cut/plasma_nominal.jsonl"));
    REQUIRE(nominal.size() == 10);
    CHECK(nominal[0].state == cut::PlasmaState::Probing);
    CHECK(nominal[1].state == cut::PlasmaState::Igniting);
    CHECK(nominal[2].state == cut::PlasmaState::Piercing);
    CHECK(nominal[3].state == cut::PlasmaState::Cutting);
    CHECK(nominal[4].thc_enabled);
    CHECK(nominal[5].thc_locked);
    CHECK_FALSE(nominal[5].thc_enabled);
    CHECK(nominal[6].thc_enabled);
    CHECK(nominal[7].thc_locked);
    CHECK(nominal[8].thc_enabled);
    CHECK(nominal.back().state == cut::PlasmaState::Idle);

    const auto broken = cut::replay_plasma(read_plasma("cut/plasma_breakaway.jsonl"));
    REQUIRE_FALSE(broken.empty());
    CHECK(broken.back().state == cut::PlasmaState::Fault);
    CHECK(broken.back().fault == cut::PlasmaFault::Breakaway);
    CHECK_FALSE(broken.back().breakaway_protective_function);
}

TEST_CASE("waterjet exact recipes work but unmodelled compensation refuses by name") {
    const json rows = read_json("cut/waterjet_recipes.json");
    std::vector<cut::WaterjetRecipe> recipes;
    for (const auto& row : rows) {
        cut::WaterjetRecipe recipe;
        recipe.key = {row.at("material"), row.at("thickness_mm"), row.at("orifice_mm"),
                      row.at("mixing_tube_mm")};
        recipe.profile.pressure_mpa = row.at("pressure_mpa");
        recipe.profile.abrasive_g_min = row.at("abrasive_g_min");
        recipe.profile.orifice_mm = row.at("orifice_mm");
        recipe.profile.mixing_tube_mm = row.at("mixing_tube_mm");
        recipe.profile.kerf_mm = row.at("kerf_mm");
        recipe.profile.feed_mm_min = row.at("feed_mm_min");
        recipe.provenance = row.at("provenance");
        recipes.push_back(recipe);
    }
    cut::WaterjetRecipe resolved;
    REQUIRE(cut::resolve_waterjet_recipe(recipes[0].key, recipes, &resolved).ok);
    cut::Result plan_status;
    const auto plan = cut::plan_vector(
        {Path2{{0, 0}, {10, 0}}}, cut::Profile{resolved.profile}, &plan_status);
    REQUIRE(plan_status.ok);
    const auto waterjet_nc = cut::post_waterjet_linuxcnc(plan, resolved.profile);
    REQUIRE(waterjet_nc.ok);
    CHECK(waterjet_nc.nc.find("M67 E0 Q350") != std::string::npos);
    CHECK(waterjet_nc.nc.find("M62 P0") != std::string::npos);
    CHECK(waterjet_nc.nc.find("M64 P1") != std::string::npos);
    cut::WaterjetRecipeKey miss = recipes[0].key;
    miss.thickness_mm = 6.1;
    const auto missing = cut::resolve_waterjet_recipe(miss, recipes, nullptr);
    CHECK_FALSE(missing.ok);
    CHECK(missing.reason == "waterjet_recipe_exact_row_missing");
    resolved.profile.request_taper_compensation = true;
    const auto taper = cut::validate_profile(cut::Profile{resolved.profile});
    CHECK_FALSE(taper.ok);
    CHECK(taper.reason == "waterjet_taper_compensation_unmodelled");
    resolved.profile.request_taper_compensation = false;
    resolved.profile.request_jet_lag_compensation = true;
    const auto lag = cut::validate_profile(cut::Profile{resolved.profile});
    CHECK_FALSE(lag.ok);
    CHECK(lag.reason == "waterjet_jet_lag_unmodelled");
}

TEST_CASE("family operation advertisements are total and unsupported capabilities are named") {
    for (const OpType type : {OpType::TurnFace, OpType::TurnRough, OpType::TurnFinish,
                              OpType::TurnGroove, OpType::TurnThread, OpType::TurnPart,
                              OpType::TurnDrill})
        CHECK(turn::operation_construction_status(type).ok);
    CHECK(cut::operation_construction_status(OpType::Cut2D).ok);
    CHECK(turn::operation_construction_status(OpType::Cut2D).reason ==
          "turn_operation_not_advertised");
    CHECK(cut::operation_construction_status(OpType::TurnFace).reason ==
          "cut_operation_not_advertised");

    for (const auto kind : {cut::ProcessKind::Laser, cut::ProcessKind::Plasma,
                            cut::ProcessKind::Waterjet}) {
        const auto report = cut::capability_report(kind, "art:test");
        REQUIRE(report.complete());
        CHECK(report.levels.at(chudware::device::CapabilityLevel::Execute).truth ==
              chudware::device::CapabilityTruthValue::Unsupported);
        CHECK_FALSE(report.levels.at(chudware::device::CapabilityLevel::Execute).why.empty());
        CHECK(report.levels.at(chudware::device::CapabilityLevel::SafetyIntegration).truth ==
              chudware::device::CapabilityTruthValue::Unsupported);
    }
    const auto turning = turn::capability_report("art:turn");
    REQUIRE(turning.complete());
    CHECK(turning.levels.at(chudware::device::CapabilityLevel::Execute).truth ==
          chudware::device::CapabilityTruthValue::Unsupported);
}

// ── turning: profiles, insert reach, compensation, cycles, workholding ──────────
namespace {

constexpr double kPi = 3.14159265358979323846;

bool contains(const std::string& s, const std::string& needle) { return s.find(needle) != std::string::npos; }

json zr(std::initializer_list<std::array<double, 2>> pts) {
    json a = json::array();
    for (const auto& p : pts) a.push_back(json::array({p[0], p[1]}));
    return a;
}

// largest profile radius at axial position z (the part surface a tool from outside meets)
double surface_r(const json& prof, double z) {
    double best = -1;
    for (size_t i = 0; i + 1 < prof.size(); ++i) {
        double z0 = prof[i][0], r0 = prof[i][1], z1 = prof[i + 1][0], r1 = prof[i + 1][1];
        if (z < std::min(z0, z1) - 1e-9 || z > std::max(z0, z1) + 1e-9) continue;
        if (std::fabs(z1 - z0) < 1e-12) best = std::max({best, r0, r1});
        else best = std::max(best, r0 + (r1 - r0) * (z - z0) / (z1 - z0));
    }
    return best;
}

Tool insert(int number, ToolType type, double nose, double included = 0, double lead = 0,
            double width = 12) {
    Tool t;
    t.number = number;
    t.name = "T" + std::to_string(number);
    t.type = type;
    t.corner_radius = nose;
    t.tip_angle = included;
    t.lead_angle = lead;
    t.diameter = width;
    return t;
}

OpContext lathe_ctx(const Tool& tool, double stock_r = 16, double z_lo = -60, double z_hi = 0) {
    OpContext ctx;
    ctx.machine.kind = MachineKind::Lathe;
    ctx.material_id = "aluminum";
    ctx.tool = tool;
    ctx.stock.type = StockType::Cylinder;
    ctx.stock.radius = stock_r;
    ctx.stock.base = {0, 0, z_lo};
    ctx.stock.height = z_hi - z_lo;
    return ctx;
}

Operation turn_op(OpType type, const json& profile = json()) {
    Operation op;
    op.id = "op";
    op.type = type;
    op.rpm = 1000;
    op.feed = 200;
    if (!profile.is_null()) op.geometry["profile"] = profile;
    return op;
}

std::string post_lathe(const OpContext& ctx, const Operation& op, const Toolpath& tp,
                       const std::string& dialect, PostResult* out = nullptr) {
    Setup setup;
    setup.machine = ctx.machine;
    setup.stock = ctx.stock;
    setup.operations = {op};
    ToolLibrary lib{{ctx.tool}};
    PostResult r = post_setup(setup, lib, dialect, {tp}, PostOptions{});
    if (out) *out = r;
    REQUIRE_MESSAGE(r.ok, r.error);
    return r.gcode;
}

// a shaft with a 45 deg flanked neck between Z-10 and Z-21 and a shoulder at Z-25
const json kNeck = zr({{0, 10}, {-10, 10}, {-13, 7}, {-18, 7}, {-21, 10}, {-25, 10}, {-25, 15}, {-40, 15}});

}  // namespace

TEST_CASE("turn profile reader flattens bulge arcs and rejects diameters below zero") {
    std::string err;
    // quarter circle radius 5 centred at (z=-5, r=5): from (0,5) to (-5,10), counter-clockwise
    json prof = json::array({json::array({0.0, 5.0, std::tan(kPi / 8)}), json::array({-5.0, 10.0})});
    auto pts = turn::read_profile(prof, 0.01, &err);
    REQUIRE(pts.size() > 4);
    for (const auto& p : pts) CHECK(std::hypot(p.z + 5.0, p.r - 5.0) == doctest::Approx(5.0).epsilon(1e-6));
    CHECK(pts.back().z == doctest::Approx(-5.0));
    CHECK(turn::read_profile(zr({{0, -1}, {-5, 2}}), 0.01, &err).empty());
    CHECK(contains(err, "radius"));
}

TEST_CASE("turn insert model derives dive and climb limits from the insert shape") {
    Operation op;
    const auto cnmg = turn::cutter_for(insert(1, ToolType::TurningGeneral, 0.8), op);
    CHECK(cnmg.dive_deg == doctest::Approx(5.0));
    CHECK(cnmg.climb_deg == doctest::Approx(95.0));
    const auto vnmg = turn::cutter_for(insert(1, ToolType::TurningGeneral, 0.4, 35, 93), op);
    CHECK(vnmg.dive_deg == doctest::Approx(52.0));
    op.id_op = true;
    op.back_turn = true;
    const auto bar = turn::cutter_for(insert(1, ToolType::BoringBarID, 0.4), op);
    CHECK(bar.sr() == -1);
    CHECK(bar.sz() == -1);
}

TEST_CASE("turn rough never cuts below the profile and leaves what the insert cannot reach") {
    for (const bool sharp : {false, true}) {
        CAPTURE(sharp);
        Tool tool = sharp ? insert(1, ToolType::TurningGeneral, 0, 35, 93)
                          : insert(1, ToolType::TurningGeneral, 0, 80, 95);
        OpContext ctx = lathe_ctx(tool);
        Operation op = turn_op(OpType::TurnRough, kNeck);
        op.stepdown = 1.0;
        op.stock_to_leave = 0.2;
        GenResult r = gen_turn_rough(op, ctx);
        REQUIRE_MESSAGE(r.ok, r.error);
        double deepest_in_neck = 1e9;
        for (const Move& m : r.path.moves) {
            if (m.kind != MoveKind::Cut) continue;
            CHECK(m.to.z >= -40.0 - 1e-6);  // never past the profile's chuck-side end
            const double s = surface_r(kNeck, std::max(-40.0, std::min(0.0, m.to.z)));
            CHECK(m.to.x >= s + 0.2 - 1e-3);  // stock_to_leave is respected everywhere
            if (m.to.z < -12.5 && m.to.z > -17.5) deepest_in_neck = std::min(deepest_in_neck, m.to.x);
        }
        bool left_warning = false;
        for (const auto& w : r.warnings) left_warning |= contains(w, "material is left");
        if (sharp) {
            CHECK_FALSE(left_warning);
            CHECK(deepest_in_neck == doctest::Approx(7.2).epsilon(0.01));
        } else {
            // a CNMG cannot dive 45 deg into the neck: it skims it and says so
            CHECK(left_warning);
            CHECK(deepest_in_neck > 9.0);
        }
    }
}

TEST_CASE("turn rough removes the bar down to the profile in the axisymmetric sim") {
    Tool tool = insert(1, ToolType::TurningGeneral, 0.4);
    OpContext ctx = lathe_ctx(tool, 16, -40, 2);
    Operation op = turn_op(OpType::TurnRough, zr({{0, 10}, {-20, 10}, {-20, 14}, {-40, 14}}));
    op.stepdown = 1.5;
    op.stock_to_leave = 0.2;
    GenResult r = gen_turn_rough(op, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    Setup su;
    su.machine = ctx.machine;
    su.stock = ctx.stock;
    su.operations = {op};
    SimResult sim = simulate_setup(su, ToolLibrary{{tool}}, {r.path}, {}, SimOptions{0.25});
    REQUIRE(sim.ok);
    // the turned body keeps stock_to_leave; past the free end the bar is turned to the end
    // diameter (the face allowance is left for turn_face)
    const double ideal = kPi * (10.2 * 10.2 * 22 + 14.2 * 14.2 * 20);
    CHECK(sim.remaining_volume_mm3 == doctest::Approx(ideal).epsilon(0.03));
}

TEST_CASE("turn rough bores an ID from an existing hole and refuses without one") {
    Tool bar = insert(2, ToolType::BoringBarID, 0.4);
    OpContext ctx = lathe_ctx(bar, 30, -30, 0);
    Operation op = turn_op(OpType::TurnRough, zr({{0, 12}, {-25, 12}}));
    op.id_op = true;
    op.stepdown = 1.0;
    op.stock_to_leave = 0.2;
    GenResult missing = gen_turn_rough(op, ctx);
    CHECK_FALSE(missing.ok);
    CHECK(contains(missing.error, "bore"));
    op.extra["bore_radius"] = 6.0;
    GenResult r = gen_turn_rough(op, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    double widest = 0;
    for (const Move& m : r.path.moves) {
        CHECK(m.to.x >= -1e-9);
        if (m.kind == MoveKind::Cut) {
            CHECK(m.to.x <= 12.0 - 0.2 + 1e-3);
            widest = std::max(widest, m.to.x);
        }
    }
    CHECK(widest == doctest::Approx(11.8).epsilon(0.01));
    Setup su;
    su.machine = ctx.machine;
    su.stock = ctx.stock;
    su.operations = {op};
    SimResult sim = simulate_setup(su, ToolLibrary{{bar}}, {r.path}, {}, SimOptions{0.25});
    REQUIRE(sim.ok);
    // only the bore is opened: the bar's outside is untouched
    CHECK(sim.removed_volume_mm3 == doctest::Approx(kPi * 11.8 * 11.8 * 25).epsilon(0.05));
}

TEST_CASE("turn rough back-turning feeds away from the chuck") {
    OpContext ctx = lathe_ctx(insert(1, ToolType::TurningGeneral, 0.4));
    Operation op = turn_op(OpType::TurnRough, zr({{-30, 10}, {-20, 10}}));
    op.back_turn = true;
    op.stepdown = 1.0;
    GenResult r = gen_turn_rough(op, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    int toward = 0, away = 0;
    Vec3 prev = r.path.moves.front().to;
    for (const Move& m : r.path.moves) {
        if (m.kind == MoveKind::Cut && std::fabs(m.to.x - prev.x) < 1e-9 && std::fabs(m.to.z - prev.z) > 1.0)
            (m.to.z > prev.z ? away : toward)++;
        prev = m.to;
    }
    CHECK(away > 3);
    CHECK(toward == 0);
}

TEST_CASE("turn finish compensates the nose radius in CAM or hands it to G41/G42") {
    Tool tool = insert(1, ToolType::TurningGeneral, 0.8);
    OpContext ctx = lathe_ctx(tool);
    const json prof = zr({{0, 8}, {-2, 10}, {-20, 10}});
    Operation op = turn_op(OpType::TurnFinish, prof);
    GenResult r = gen_turn_finish(op, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    // imaginary tip: on the 45 deg chamfer it runs (1 - sin45)R inside the line, on the
    // cylinder exactly at the radius
    const double d = 0.8 * (1 - std::sqrt(0.5));
    bool chamfer_start = false, cylinder = false;
    for (const Move& m : r.path.moves) {
        if (m.kind == MoveKind::Lead && std::fabs(m.to.z + d) < 1e-6 && std::fabs(m.to.x - (8 - d)) < 1e-6)
            chamfer_start = true;
        if (m.kind == MoveKind::Cut && m.to.z < -19) cylinder |= std::fabs(m.to.x - 10) < 1e-9;
    }
    CHECK(chamfer_start);
    CHECK(cylinder);

    op.comp_in_control = true;
    GenResult ctl = gen_turn_finish(op, ctx);
    REQUIRE(ctl.ok);
    bool on_profile = false;
    for (const Move& m : ctl.path.moves)
        if (m.kind == MoveKind::Lead && std::fabs(m.to.z) < 1e-9 && std::fabs(m.to.x - 8) < 1e-9) on_profile = true;
    CHECK(on_profile);
    const std::string nc = post_lathe(ctx, op, ctl.path, "linuxcnc_lathe");
    const size_t g42 = nc.find("G42"), g40 = nc.rfind("G40");
    REQUIRE(g42 != std::string::npos);
    REQUIRE(g40 != std::string::npos);
    CHECK(g42 < g40);
    op.id_op = true;
    op.extra["bore_radius"] = 5.0;
    op.geometry["profile"] = zr({{0, 12}, {-2, 10}, {-20, 10}});  // bore with an entry chamfer
    ctx.tool = insert(1, ToolType::BoringBarID, 0.4);
    GenResult bore = gen_turn_finish(op, ctx);
    REQUIRE(bore.ok);
    CHECK(contains(post_lathe(ctx, op, bore.path, "linuxcnc_lathe"), "G41"));
}

TEST_CASE("turn finish refuses a profile the insert cannot follow") {
    OpContext ctx = lathe_ctx(insert(1, ToolType::TurningGeneral, 0.4));
    GenResult r = gen_turn_finish(turn_op(OpType::TurnFinish, kNeck), ctx);
    CHECK_FALSE(r.ok);
    CHECK(contains(r.error, "cannot follow"));
    CHECK(contains(r.error, "Z-10.000"));
    ctx.tool = insert(1, ToolType::TurningGeneral, 0.4, 35, 93);
    CHECK(gen_turn_finish(turn_op(OpType::TurnFinish, kNeck), ctx).ok);
}

TEST_CASE("turn face crosses the centre by the nose radius and lifts off before returning") {
    OpContext ctx = lathe_ctx(insert(1, ToolType::TurningGeneral, 0.8), 20, -40, 1);
    Operation op = turn_op(OpType::TurnFace);
    op.heights.top = 1;
    op.heights.bottom = 0;
    GenResult r = gen_turn_face(op, ctx);
    REQUIRE(r.ok);
    double min_x = 1e9;
    for (size_t i = 0; i < r.path.moves.size(); ++i) {
        const Move& m = r.path.moves[i];
        if (m.kind == MoveKind::Cut) min_x = std::min(min_x, m.to.x);
        // no rapid drags across a face at the depth just cut
        if (i > 0 && m.kind == MoveKind::Rapid && r.path.moves[i - 1].kind == MoveKind::Cut)
            CHECK(m.to.z > r.path.moves[i - 1].to.z);
    }
    CHECK(min_x == doctest::Approx(-0.8));
    CHECK(r.path.moves.front().to.x > 20);  // approach outside the stock, not the profile
}

TEST_CASE("turn thread plan: infeed modes, flank infeed, internal, taper, multi-start") {
    Operation op = turn_op(OpType::TurnThread, zr({{0, 10}, {-20, 10}}));
    op.thread_pitch = 1.5;
    op.thread_depth = 0.92;
    op.infeed = 0.3;
    Stock st;
    auto area = turn::plan_thread(op, st);
    REQUIRE(area.ok);
    CHECK(area.passes.size() == 10 + 1);  // ceil((0.92/0.3)^2) = 10, plus a spring pass
    CHECK(area.passes[1].depth == doctest::Approx(0.3 * std::sqrt(2.0)));
    op.infeed_mode = "constant_depth";
    auto depth = turn::plan_thread(op, st);
    CHECK(depth.passes.size() == 4 + 1);
    CHECK(depth.passes[1].depth == doctest::Approx(0.6));
    op.infeed_angle = 29.5;
    CHECK(turn::plan_thread(op, st).passes.back().z_shift == doctest::Approx(0.92 * std::tan(29.5 * kPi / 180)));
    op.id_op = true;
    auto internal = turn::plan_thread(op, st);
    CHECK(internal.cut_r(-20, internal.depth) == doctest::Approx(10.92));
    CHECK(internal.drive_r < 10);
    op.id_op = false;
    op.thread_taper = 0.5;
    CHECK(turn::plan_thread(op, st).cut_r(-20, 0) == doctest::Approx(10.5));

    op.thread_taper = 0;
    op.infeed_mode = "constant_area";
    op.infeed_angle = 0;
    op.thread_starts = 2;
    OpContext ctx = lathe_ctx(insert(1, ToolType::ThreadingTool, 0.1));
    GenResult r = gen_turn_thread(op, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    std::vector<double> starts;
    for (size_t i = 1; i < r.path.moves.size(); ++i)
        if (r.path.moves[i].kind == MoveKind::Cut) {
            CHECK(r.path.moves[i].feed == doctest::Approx(3.0 * 1000));  // lead 3 mm/rev
            starts.push_back(r.path.moves[i - 1].to.z);
        }
    CHECK(starts.size() == 2 * 11);
    CHECK(starts[11] - starts[0] == doctest::Approx(1.5));  // second start a pitch over
    op.surface_speed_mode = "css";
    CHECK(contains(gen_turn_thread(op, ctx).error, "fixed spindle"));
}

TEST_CASE("lathe posts emit each controller's thread cycle or long-hand G32/G33") {
    OpContext ctx = lathe_ctx(insert(1, ToolType::ThreadingTool, 0.1));
    Operation op = turn_op(OpType::TurnThread, zr({{0, 10}, {-20, 10}}));
    op.thread_pitch = 1.5;
    op.thread_depth = 0.92;
    op.infeed = 0.3;
    op.infeed_angle = 29.5;
    GenResult r = gen_turn_thread(op, ctx);
    REQUIRE(r.ok);
    const std::string fanuc = post_lathe(ctx, op, r.path, "fanuc_lathe");
    CHECK(contains(fanuc, "G76 P010060 Q50 R0"));
    CHECK(contains(fanuc, "G76 X18.160 Z-20.000 P920 Q300 F1.5"));
    CHECK(contains(fanuc, "X22.000 Z3.000"));
    CHECK_FALSE(contains(fanuc, "G90"));  // a turning cycle on Fanuc lathes, not absolute mode
    CHECK(contains(fanuc, "T0101"));
    CHECK(contains(fanuc, "%\nO1000\n"));
    CHECK_FALSE(contains(fanuc, "M6"));
    CHECK(contains(fanuc, "G97"));
    const std::string haas = post_lathe(ctx, op, r.path, "haas_lathe");
    CHECK(contains(haas, "G76 X18.160 Z-20.000 K0.920 D0.300 F1.5 A60 P1"));
    const std::string lcnc = post_lathe(ctx, op, r.path, "linuxcnc_lathe");
    CHECK(contains(lcnc, "G76 P1.5 Z-20.000 I-2.000 J0.600 R2 K1.840 Q29.5 H1"));
    op.cycle = "longhand";
    const std::string g32 = post_lathe(ctx, op, r.path, "fanuc_lathe");
    CHECK(contains(g32, "G32 X"));
    CHECK(contains(g32, " F1.5"));
    CHECK_FALSE(contains(g32, "G76"));
    const std::string g33 = post_lathe(ctx, op, r.path, "linuxcnc_lathe");
    CHECK(contains(g33, "G33 X"));
    CHECK(contains(g33, " K1.5"));
    // LinuxCNC's G76 has no tapered thread: fall back to G33 with a warning
    op.cycle = "drill";
    op.thread_taper = 0.4;
    GenResult tapered = gen_turn_thread(op, ctx);
    REQUIRE(tapered.ok);
    PostResult pr;
    const std::string lt = post_lathe(ctx, op, tapered.path, "linuxcnc_lathe", &pr);
    CHECK(contains(lt, "G33 X"));
    REQUIRE_FALSE(pr.warnings.empty());
    CHECK(contains(pr.warnings.front(), "long-hand"));
    CHECK(contains(post_lathe(ctx, op, tapered.path, "fanuc_lathe"), " R-0.400"));
}

TEST_CASE("fanuc and haas lathe posts emit G71/G70 for canned roughing, long-hand otherwise") {
    OpContext ctx = lathe_ctx(insert(1, ToolType::TurningGeneral, 0.8), 16, -40, 1);
    Operation op = turn_op(OpType::TurnRough, zr({{0, 8}, {-15, 8}, {-15, 12}, {-30, 12}}));
    op.cycle = "canned";
    op.stepdown = 2;
    op.stock_to_leave = 0.25;
    op.stock_to_leave_axial = 0.1;
    op.finish_passes = 1;
    GenResult r = gen_turn_rough(op, ctx);
    REQUIRE(r.ok);
    const std::string fanuc = post_lathe(ctx, op, r.path, "fanuc_lathe");
    CHECK(contains(fanuc, "G71 U2.000 R0.500"));
    // N-lines are on in the Fanuc dialect, so P/Q name the profile's own sequence numbers
    const size_t p = fanuc.find("G71 P");
    REQUIRE(p != std::string::npos);
    const int ns = std::stoi(fanuc.substr(p + 5));
    CHECK(contains(fanuc, "N" + std::to_string(ns) + " G0 X16.000\n"));
    CHECK(contains(fanuc, "U0.500 W0.100"));
    CHECK(contains(fanuc, "G70 P" + std::to_string(ns)));
    const std::string haas = post_lathe(ctx, op, r.path, "haas_lathe");
    CHECK(contains(haas, "G71 P9000 Q9001 U0.500 W0.100 D2.000"));
    CHECK(contains(haas, "N9000 G0 X16.000\n"));
    CHECK(contains(haas, "N9001 G1 X24.000 Z-30.000"));
    // a pocket makes it type II (Z on the first block); an undercut falls back to long-hand
    op.geometry["profile"] = zr({{0, 10}, {-10, 10}, {-12, 8}, {-18, 8}, {-20, 12}, {-30, 12}});
    CHECK(contains(post_lathe(ctx, op, r.path, "haas_lathe"), "N9000 G0 X20.000 Z0.000"));
    op.geometry["profile"] = zr({{0, 10}, {-10, 10}, {-8, 12}, {-30, 12}});
    PostResult pr;
    const std::string lh = post_lathe(ctx, op, r.path, "fanuc_lathe", &pr);
    CHECK_FALSE(contains(lh, "G71"));
    REQUIRE_FALSE(pr.warnings.empty());
    CHECK(contains(pr.warnings.front(), "reverses in Z"));
    CHECK(contains(post_lathe(ctx, op, r.path, "linuxcnc_lathe"), "G1 "));
}

TEST_CASE("lathe post leaves CSS with G97 before a fixed-rpm S word, and arcs can post R") {
    OpContext ctx = lathe_ctx(insert(1, ToolType::TurningGeneral, 0.4));
    Setup setup;
    setup.machine = ctx.machine;
    setup.stock = ctx.stock;
    Operation css = turn_op(OpType::TurnFinish);
    css.id = "css";
    css.surface_speed_mode = "css";
    css.css = 180;
    css.max_turn_rpm = 3000;
    Operation fixed = turn_op(OpType::TurnFinish);
    fixed.id = "fixed";
    setup.operations = {css, fixed};
    Toolpath a, b;
    a.op_id = "css"; a.tool_number = 1;
    a.moves = {{MoveKind::Rapid, {12, 0, 1}, false, {}, 0, 1500, 0}, {MoveKind::Cut, {10, 0, -5}, false, {}, 200, 0, 0}};
    b.op_id = "fixed"; b.tool_number = 1;
    b.moves = {{MoveKind::Rapid, {12, 0, 1}, false, {}, 0, 900, 0},
               {MoveKind::Arc, {10, 0, -1}, true, {12, 0, -1}, 200, 0, 0}};
    PostOptions opt;
    opt.overrides = {{"turn_arc_ik", false}};
    PostResult r = post_setup(setup, ToolLibrary{{ctx.tool}}, "fanuc_lathe", {a, b}, opt);
    REQUIRE_MESSAGE(r.ok, r.error);
    const size_t g96 = r.gcode.find("G96 S180"), g97 = r.gcode.find("G97", g96), s900 = r.gcode.find("S900");
    REQUIRE(g96 != std::string::npos);
    REQUIRE(g97 != std::string::npos);
    REQUIRE(s900 != std::string::npos);
    CHECK(g97 < s900);
    CHECK(contains(r.gcode, "G3 X20.000 Z-1.000 R2.000"));
}

TEST_CASE("turn groove: wide multi-plunge, chamfered finish, ID and face grooves") {
    Tool groover = insert(3, ToolType::GroovingTool, 0.2, 0, 0, 3.0);
    OpContext ctx = lathe_ctx(groover, 20);
    Operation op = turn_op(OpType::TurnGroove);
    op.geometry["grooves"] = json::array({json{{"z_lo", -20}, {"z_hi", -10}, {"bottom_r", 15}}});
    op.chamfer = 0.5;
    op.stock_to_leave = 0.1;
    GenResult r = gen_turn_groove(op, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    std::vector<double> plunge_z;
    bool chamfer = false, floor = false;
    for (const Move& m : r.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        CHECK(m.to.z >= -20.5 - 1e-9);
        CHECK(m.to.z + 3.0 <= -10 + 0.5 + 1e-9);  // insert never past the high wall's chamfer
        CHECK(m.to.x >= 15 - 1e-9);
        if (std::fabs(m.to.x - 15.1) < 1e-9 &&
            std::find(plunge_z.begin(), plunge_z.end(), m.to.z) == plunge_z.end()) plunge_z.push_back(m.to.z);
        chamfer |= std::fabs(m.to.x - 19.5) < 1e-9 && std::fabs(m.to.z + 13.0) < 1e-9;
        floor |= std::fabs(m.to.x - 15) < 1e-9 && std::fabs(m.to.z + 20) < 1e-9;
    }
    CHECK(plunge_z.size() >= 4);
    CHECK(chamfer);
    CHECK(floor);

    op.geometry["grooves"] = json::array({json{{"z_lo", -12}, {"z_hi", -10}, {"bottom_r", 15}}});
    CHECK(contains(gen_turn_groove(op, ctx).error, "insert is 3.000"));

    op.chamfer = 0;
    op.stock_to_leave = 0;
    op.id_op = true;
    op.geometry["grooves"] = json::array({json{{"z_lo", -20}, {"z_hi", -14}, {"bottom_r", 9}}});
    CHECK_FALSE(gen_turn_groove(op, ctx).ok);  // no bore to start from
    op.extra["bore_radius"] = 6.0;
    GenResult id = gen_turn_groove(op, ctx);
    REQUIRE(id.ok);
    for (const Move& m : id.path.moves) CHECK(m.to.x <= 9.0 + 1e-9);

    op.id_op = false;
    op.geometry["grooves"] = json::array({json{{"face", true}, {"r_in", 8}, {"r_out", 14}, {"z_bottom", -4}}});
    GenResult face = gen_turn_groove(op, ctx);
    REQUIRE_MESSAGE(face.ok, face.error);
    for (const Move& m : face.path.moves) {
        CHECK(m.to.x >= 8 - 1e-9);
        CHECK(m.to.x + 3.0 <= 14 + 1e-9);
        if (m.kind == MoveKind::Cut) CHECK(m.to.z >= -4 - 1e-9);
    }
    ctx.tool = insert(1, ToolType::TurningGeneral, 0.4);
    CHECK(contains(gen_turn_groove(op, ctx).error, "grooving_tool"));
}

TEST_CASE("turn part: back-edge chamfer and reduced feed near the centre") {
    Tool blade = insert(4, ToolType::PartingTool, 0.1, 0, 0, 3.0);
    OpContext ctx = lathe_ctx(blade, 12);
    Operation op = turn_op(OpType::TurnPart);
    op.geometry["points"] = json::array({json::array({-30, 0})});
    op.chamfer = 0.5;
    op.plunge = 40;
    op.slow_radius = 3;
    op.slow_feed_scale = 0.5;
    GenResult r = gen_turn_part(op, ctx);
    REQUIRE(r.ok);
    bool rolled = false;
    double centre_feed = 0, outer_feed = 0;
    for (size_t i = 1; i < r.path.moves.size(); ++i) {
        const Move& m = r.path.moves[i];
        const Move& p = r.path.moves[i - 1];
        if (m.kind != MoveKind::Cut) continue;
        if (std::fabs(p.to.z + 29.5) < 1e-9 && std::fabs(m.to.z + 30) < 1e-9 && std::fabs(m.to.x - 11.5) < 1e-9)
            rolled = true;
        if (m.to.x < 1e-9) centre_feed = m.feed;
        if (m.to.x > 5) outer_feed = m.feed;
    }
    CHECK(rolled);
    CHECK(outer_feed == doctest::Approx(40));
    CHECK(centre_feed == doctest::Approx(20));
}

TEST_CASE("turn drill taps on the centreline: G33.1 on LinuxCNC, G32 with M4 reversal on Fanuc") {
    Tool tap;
    tap.number = 5; tap.type = ToolType::Tap; tap.diameter = 8; tap.thread_pitch = 1.25;
    OpContext ctx = lathe_ctx(tap);
    Operation op = turn_op(OpType::TurnDrill);
    op.cycle = "tap";
    op.rpm = 300;
    op.heights.top = 0;
    op.heights.bottom = -15;
    GenResult r = gen_turn_drill(op, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(contains(post_lathe(ctx, op, r.path, "linuxcnc_lathe"), "G33.1 Z-15.000 K1.25"));
    const std::string fanuc = post_lathe(ctx, op, r.path, "fanuc_lathe");
    const size_t in = fanuc.find("G32 X0.000 Z-15.000 F1.25"), rev = fanuc.find("M4", in);
    REQUIRE(in != std::string::npos);
    REQUIRE(rev != std::string::npos);
    CHECK(fanuc.find("G32 X0.000 Z1.000 F1.25", rev) != std::string::npos);

    op.cycle = "chipbreak";
    op.peck = 4;
    op.break_chip = 0.5;
    ctx.tool = insert(6, ToolType::Drill, 0, 0, 0, 10);
    GenResult cb = gen_turn_drill(op, ctx);
    REQUIRE(cb.ok);
    for (const Move& m : cb.path.moves)
        if (m.kind == MoveKind::Rapid && m.to.z < -1) CHECK(m.to.z < -3.0);  // short break, stays in the hole
    Setup su;
    su.machine = ctx.machine;
    su.stock = ctx.stock;
    su.operations = {op};
    SimResult sim = simulate_setup(su, ToolLibrary{{ctx.tool}}, {cb.path}, {}, SimOptions{0.25});
    REQUIRE(sim.ok);
    CHECK(sim.removed_volume_mm3 == doctest::Approx(kPi * 25 * 15).epsilon(0.05));
}

TEST_CASE("turning toolpaths stay out of the chuck jaws and the tailstock centre") {
    OpContext ctx = lathe_ctx(insert(1, ToolType::TurningGeneral, 0.4), 16, -80, 0);
    ctx.workholding.declared = true;
    ctx.workholding.kind = WorkholdingKind::ThreeJawChuck;
    ctx.workholding.body_face_z_mm = -80;
    ctx.workholding.jaw_length_mm = 30;
    ctx.workholding.grip_radius_mm = 16;
    const json prof = zr({{0, 10}, {-60, 10}});  // reaches inside the jaws (safe Z is -49)
    GenResult fin = gen_turn_finish(turn_op(OpType::TurnFinish, prof), ctx);
    CHECK_FALSE(fin.ok);
    CHECK(contains(fin.error, "workholding"));
    Operation rough = turn_op(OpType::TurnRough, prof);
    rough.stepdown = 2;
    GenResult r = gen_turn_rough(rough, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    bool warned = false;
    for (const auto& w : r.warnings) warned |= contains(w, "chuck");
    CHECK(warned);
    for (const Move& m : r.path.moves) CHECK(m.to.z >= -49 - 1e-6);

    ctx.workholding.tailstock = true;
    ctx.workholding.tailstock_z_mm = 0;
    ctx.workholding.tailstock_radius_mm = 4;
    Operation face = turn_op(OpType::TurnFace);
    face.heights.top = 0.5;
    face.heights.bottom = 0;
    GenResult f = gen_turn_face(face, ctx);
    CHECK_FALSE(f.ok);
    CHECK(contains(f.error, "tailstock"));
}

TEST_CASE("turning fields and workholding round-trip through JSON") {
    Operation op = turn_op(OpType::TurnThread);
    op.back_turn = true;
    op.chamfer = 0.4;
    op.thread_starts = 3;
    op.thread_taper = 0.2;
    op.infeed_angle = 29.5;
    op.infeed_mode = "constant_depth";
    op.slow_radius = 2;
    Operation back = Operation::from_json(op.to_json());
    CHECK(back.back_turn);
    CHECK(back.thread_starts == 3);
    CHECK(back.infeed_mode == "constant_depth");
    CHECK(back.infeed_angle == doctest::Approx(29.5));
    json bad = op.to_json();
    bad["infeed_mode"] = "fast";
    CHECK_THROWS(Operation::from_json(bad));
    Setup su;
    su.workholding.declared = true;
    su.workholding.kind = WorkholdingKind::BetweenCenters;
    su.workholding.tailstock_z_mm = 120;
    Setup su2 = Setup::from_json(su.to_json());
    CHECK(su2.workholding.declared);
    CHECK(su2.workholding.kind == WorkholdingKind::BetweenCenters);
    CHECK(su2.workholding.tailstock);
    CHECK_FALSE(Setup::from_json(Setup{}.to_json()).workholding.declared);
    Tool t = insert(1, ToolType::TurningGeneral, 0.4, 55, 93);
    CHECK(Tool::from_json(t.to_json()).lead_angle == doctest::Approx(93));
}

TEST_CASE("cam_audit reads lathe cycles: G32/G76/G71 blocks and system-A G98/G99") {
    OpContext ctx = lathe_ctx(insert(1, ToolType::TurningGeneral, 0.4), 16, -40, 1);
    ctx.machine.travel = {100, 0, 300};
    ctx.machine.max_rpm = 4000;
    Operation thread = turn_op(OpType::TurnThread, zr({{0, 10}, {-20, 10}}));
    thread.id = "thr";
    thread.thread_pitch = 2.5;  // lead above the 2 mm/rev G95 feed band: it is not a feed
    thread.cycle = "longhand";
    thread.extra["feed_mode"] = "per_rev";
    Operation rough = turn_op(OpType::TurnRough, zr({{0, 8}, {-15, 8}, {-15, 12}, {-30, 12}}));
    rough.id = "rgh";
    rough.cycle = "canned";
    rough.extra["feed_mode"] = "per_rev";
    rough.feed = 0.25;  // mm/rev under per_rev
    GenResult t = gen_turn_thread(thread, ctx);
    GenResult r = gen_turn_rough(rough, ctx);
    REQUIRE(t.ok);
    REQUIRE(r.ok);
    Setup su;
    su.machine = ctx.machine;
    su.stock = ctx.stock;
    su.operations = {thread, rough};
    Job job;
    job.tools = ToolLibrary{{ctx.tool}};
    job.setups = {su};
    for (const char* dialect : {"fanuc_lathe", "linuxcnc_lathe"}) {
        CAPTURE(dialect);
        PostResult p = post_setup(su, job.tools, dialect, {t.path, r.path}, PostOptions{});
        REQUIRE_MESSAGE(p.ok, p.error);
        json audit = audit_program(job, p.gcode, dialect, su.machine, {}, "cam_post");
        CHECK_MESSAGE(audit["ok"] == true, audit.dump());
        for (const auto& w : audit["warnings"]) CHECK_FALSE(contains(w.get<std::string>(), "unknown G-code"));
    }
}

TEST_CASE("turned profile extraction chains the XZ section from the free end, bore apart") {
    using Poly = std::vector<std::array<double, 2>>;  // (x, z)
    auto check = [](const std::vector<turn::ZR>& got, std::initializer_list<std::array<double, 2>> want) {
        REQUIRE(got.size() == want.size());
        size_t i = 0;
        for (const auto& w : want) {
            CHECK(got[i].z == doctest::Approx(w[0]));
            CHECK(got[i].r == doctest::Approx(w[1]));
            ++i;
        }
    };
    // solid stepped shaft: both halves of the section, edges in no particular order/direction
    std::vector<Poly> solid = {
        {{15, -40}, {-15, -40}},              // chuck-side face crosses the axis
        {{10, -20}, {10, 0}},                 // reversed edge
        {{-10, 0}, {10, 0}},                  // free-end face crosses the axis
        {{15, -20}, {15, -40}},
        {{10, -20}, {15, -20}},
        {{-10, 0}, {-10, -20}}, {{-10, -20}, {-15, -20}}, {{-15, -20}, {-15, -40}},
    };
    auto s = turn::turned_profiles(solid, 1e-3);
    check(s.od, {{0, 0}, {0, 10}, {-20, 10}, {-20, 15}, {-40, 15}});
    CHECK(s.id.empty());
    // the same shaft with a 5 mm bore: two closed loops, the x < 0 one ignored
    std::vector<Poly> bored = {
        {{5, 0}, {10, 0}}, {{10, 0}, {10, -20}}, {{15, -20}, {10, -20}}, {{15, -20}, {15, -40}},
        {{5, -40}, {15, -40}}, {{5, -40}, {5, 0}},
        {{-5, 0}, {-10, 0}}, {{-10, 0}, {-10, -40}}, {{-10, -40}, {-5, -40}}, {{-5, -40}, {-5, 0}},
    };
    auto b = turn::turned_profiles(bored, 1e-3);
    check(b.od, {{0, 5}, {0, 10}, {-20, 10}, {-20, 15}, {-40, 15}});
    check(b.id, {{0, 5}, {-40, 5}});
}
