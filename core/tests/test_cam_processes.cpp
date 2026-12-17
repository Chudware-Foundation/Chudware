#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "cam/audit.h"
#include "cam/op_common.h"
#include "cam/cut/process.h"
#include "cam/geometry.h"
#include "cam/session.h"
#include "cam/post.h"
#include "cam/stock_sim.h"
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
    CHECK(posted.gcode.find("G76 P1.5 Z-22.000 I-0.900 J0.300 K0.900 H1") !=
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

// ── sheet cutting: nesting, cut order and process rules, cut-head posts ──────

namespace {

Path2 rect_path(double x0, double y0, double x1, double y1) {
    return {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
}

json path_json(const Path2& p) { return to_json(p); }

bool overlap_with_gap(const Path2& a, const Path2& b, double gap) {
    // Grow both by gap/2 (minus a hair for rounding): any intersection means the
    // parts sit closer than `gap`.
    Region ra; ra.outer = geo::ensure_ccw(a);
    Region rb; rb.outer = geo::ensure_ccw(b);
    auto ga = geo::offset_region(ra, gap * 0.5 - 0.01);
    auto gb = geo::offset_region(rb, gap * 0.5 - 0.01);
    auto inter = geo::boolean_op(geo::ClipOp::Intersection, ga, gb);
    double area = 0;
    for (const Region& r : inter) area += geo::region_area(r);
    return area > 1e-6;
}

OpContext cut_ctx(MachineKind kind, double kerf) {
    OpContext ctx;
    ctx.machine.kind = kind;
    ctx.machine.kerf = kerf;
    ctx.material_id = "steel_mild";
    ctx.tool.type = kind == MachineKind::Laser ? ToolType::LaserHead : ToolType::PlasmaTorch;
    return ctx;
}

Operation cut_op(const std::vector<Path2>& contours) {
    Operation op;
    op.id = "C1";
    op.type = OpType::Cut2D;
    op.heights.top = 0; op.heights.bottom = -3; op.heights.retract = 5; op.heights.clearance = 25;
    op.feed_rate = 2000;
    op.cut_height = 1.5; op.pierce_height = 3.5; op.pierce_delay = 0.4;
    json cs = json::array();
    for (const Path2& c : contours) cs.push_back(path_json(c));
    op.geometry["contours"] = cs;
    return op;
}

// Index of the contour a cutting move lies on (within tol of the head path), or -1.
int on_contour(const Vec3& p, const std::vector<Path2>& contours, double tol) {
    for (size_t i = 0; i < contours.size(); ++i) {
        const Path2& c = contours[i];
        for (size_t k = 0; k < c.size(); ++k) {
            const Vec2& a = c[k];
            const Vec2& b = c[(k + 1) % c.size()];
            const double dx = b.x - a.x, dy = b.y - a.y;
            const double l2 = dx * dx + dy * dy;
            double t = l2 > 0 ? ((p.x - a.x) * dx + (p.y - a.y) * dy) / l2 : 0;
            t = std::max(0.0, std::min(1.0, t));
            if (std::hypot(p.x - a.x - t * dx, p.y - a.y - t * dy) < tol) return static_cast<int>(i);
        }
    }
    return -1;
}

double xy_cut_length(const Toolpath& tp) {
    double len = 0;
    for (size_t k = 1; k < tp.moves.size(); ++k) {
        const Move& m = tp.moves[k];
        if (m.kind != MoveKind::Cut && m.kind != MoveKind::Lead) continue;
        len += std::hypot(m.to.x - tp.moves[k - 1].to.x, m.to.y - tp.moves[k - 1].to.y);
    }
    return len;
}

size_t count_of(const std::string& text, const std::string& needle) {
    size_t n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
    return n;
}

Setup head_setup(MachineKind kind, const Operation& op) {
    Setup su;
    su.name = "Sheet";
    su.machine.kind = kind;
    su.operations = {op};
    return su;
}

}  // namespace

TEST_CASE("nest: rectangles fill one sheet with spacing and margin, deterministically") {
    json req{{"spacing", 5}, {"margin", 10}, {"rotation_step_deg", 90},
             {"parts", json::array({json{{"id", "plate"}, {"quantity", 12},
                                         {"contours", json::array({path_json(rect_path(0, 0, 100, 50))})}}})},
             {"sheets", json::array({json{{"id", "S1"}, {"width", 1000}, {"height", 500}}})}};
    const json a = cam_nest(req);
    const json b = cam_nest(req);
    CHECK(a.dump() == b.dump());
    REQUIRE(a["ok"] == true);
    CHECK(a["complete"] == true);
    REQUIRE(a["sheets"].size() == 1);
    REQUIRE(a["placements"].size() == 12);
    const json& sheet = a["sheets"][0];
    CHECK(sheet["contours"].size() == 12);
    CHECK(sheet["utilization"].get<double>() == doctest::Approx(12 * 5000.0 / 500000.0));
    CHECK(sheet["remnant"]["area"].get<double>() > 0);
    std::vector<Path2> placed;
    for (const auto& c : sheet["contours"]) placed.push_back(path2_from_json(c));
    for (const Path2& p : placed)
        for (const Vec2& v : p) {
            CHECK(v.x >= 10 - 1e-3); CHECK(v.x <= 990 + 1e-3);
            CHECK(v.y >= 10 - 1e-3); CHECK(v.y <= 490 + 1e-3);
        }
    for (size_t i = 0; i < placed.size(); ++i)
        for (size_t j = i + 1; j < placed.size(); ++j) CHECK_FALSE(overlap_with_gap(placed[i], placed[j], 5));
    // Bottom-left fill: the used length stays short and the remnant is on the right.
    CHECK(sheet["used_bbox"]["max"][0].get<double>() < 500);
    CHECK(sheet["remnant"]["x"].get<double>() == doctest::Approx(sheet["used_bbox"]["max"][0].get<double>() + 5));
}

TEST_CASE("nest: non-convex parts interlock without overlap") {
    const Path2 ell{{0, 0}, {80, 0}, {80, 20}, {20, 20}, {20, 80}, {0, 80}};
    json req{{"spacing", 3}, {"margin", 5}, {"rotation_step_deg", 90},
             {"parts", json::array({json{{"id", "L"}, {"quantity", 10},
                                         {"contours", json::array({path_json(ell)})}}})},
             {"sheets", json::array({json{{"width", 400}, {"height", 250}}})}};
    const json r = cam_nest(req);
    REQUIRE(r["ok"] == true);
    CHECK(r["complete"] == true);
    std::vector<Path2> placed;
    for (const auto& c : r["sheets"][0]["contours"]) placed.push_back(path2_from_json(c));
    REQUIRE(placed.size() == 10);
    for (size_t i = 0; i < placed.size(); ++i)
        for (size_t j = i + 1; j < placed.size(); ++j) CHECK_FALSE(overlap_with_gap(placed[i], placed[j], 3));
    // L shapes share bounding boxes: true-shape nesting packs them tighter than boxes.
    CHECK(r["sheets"][0]["used_bbox"]["max"][0].get<double>() < 5 + 5 * 83);
}

TEST_CASE("nest: small parts go into the hole of a frame (part in part)") {
    json frame{{"id", "frame"},
               {"contours", json::array({path_json(rect_path(0, 0, 200, 200)),
                                         path_json(rect_path(25, 25, 175, 175))})}};
    json small{{"id", "tab"}, {"quantity", 4}, {"contours", json::array({path_json(rect_path(0, 0, 60, 60))})}};
    json req{{"spacing", 2}, {"margin", 0}, {"parts", json::array({frame, small})},
             {"sheets", json::array({json{{"width", 202}, {"height", 202}}})}};
    json r = cam_nest(req);
    REQUIRE(r["ok"] == true);
    CHECK(r["complete"] == true);
    CHECK(r["sheets"].size() == 1);
    CHECK(r["sheets"][0]["part_count"] == 5);
    // Without part-in-part there is no room for the tabs.
    req["part_in_part"] = false;
    r = cam_nest(req);
    REQUIRE(r["ok"] == true);
    CHECK(r["complete"] == false);
    REQUIRE(r["unplaced"].size() == 1);
    CHECK(r["unplaced"][0]["part_id"] == "tab");
    CHECK(r["unplaced"][0]["count"] == 4);
}

TEST_CASE("nest: rotation, multiple sheets, quantities and unplaced reasons") {
    json long_part{{"id", "bar"}, {"contours", json::array({path_json(rect_path(0, 0, 300, 50))})}};
    json req{{"rotation_step_deg", 0}, {"parts", json::array({long_part})},
             {"sheets", json::array({json{{"width", 100}, {"height", 400}}})}};
    json r = cam_nest(req);
    REQUIRE(r["ok"] == true);
    CHECK(r["unplaced"][0]["reason"] == "nest_part_larger_than_sheet");
    req["rotation_step_deg"] = 90;
    r = cam_nest(req);
    CHECK(r["complete"] == true);
    CHECK(r["placements"][0]["rotation_deg"].get<double>() == doctest::Approx(90).epsilon(1e-9));

    json big{{"id", "square"}, {"quantity", 3}, {"contours", json::array({path_json(rect_path(0, 0, 300, 300))})}};
    json huge{{"id", "huge"}, {"contours", json::array({path_json(rect_path(0, 0, 500, 500))})}};
    req = json{{"parts", json::array({big, huge})},
               {"sheets", json::array({json{{"id", "A"}, {"width", 400}, {"height", 400}, {"quantity", 2}}})}};
    r = cam_nest(req);
    REQUIRE(r["ok"] == true);
    CHECK(r["sheets"].size() == 2);
    CHECK(r["stats"]["parts_placed"] == 2);
    bool exhausted = false, too_big = false;
    for (const auto& u : r["unplaced"]) {
        exhausted |= u["part_id"] == "square" && u["reason"] == "nest_sheets_exhausted" && u["count"] == 1;
        too_big |= u["part_id"] == "huge" && u["reason"] == "nest_part_larger_than_sheet";
    }
    CHECK(exhausted);
    CHECK(too_big);
}

TEST_CASE("nest: plain contour lists split into parts; bad requests are refused") {
    // Two parts, the first with a hole, given as one flat list plus a mark line.
    json req{{"contours", json::array({path_json(rect_path(0, 0, 50, 50)), path_json(rect_path(10, 10, 20, 20)),
                                       path_json(rect_path(100, 0, 130, 30))})},
             {"open_paths", json::array({json::array({json::array({30, 30}), json::array({40, 40})})})},
             {"quantity", 2}, {"spacing", 2},
             {"sheets", json::array({json{{"width", 300}, {"height", 300}}})}};
    json r = cam_nest(req);
    REQUIRE(r["ok"] == true);
    CHECK(r["stats"]["parts_placed"] == 4);
    CHECK(r["sheets"][0]["contours"].size() == 6);    // 2 x (outline + hole) + 2 x outline
    CHECK(r["sheets"][0]["open_paths"].size() == 2);   // the mark travels with its part

    bool refused = false;
    try {
        cam_nest(json{{"parts", json::array()}, {"sheets", json::array()}});
    } catch (const OpError& e) {
        refused = e.code == "invalid_params";
    }
    CHECK(refused);
    json island{{"parts", json::array({json{{"contours", json::array({path_json(rect_path(0, 0, 50, 50)),
                                                                       path_json(rect_path(10, 10, 40, 40)),
                                                                       path_json(rect_path(20, 20, 30, 30))})}}})},
                {"sheets", json::array({json{{"width", 100}, {"height", 100}}})}};
    r = cam_nest(island);
    CHECK(r["ok"] == false);
    CHECK(r["reason"] == "nest_part_island_in_hole");
}

TEST_CASE("nest output feeds a Cut2D operation") {
    json req{{"spacing", 4}, {"margin", 5},
             {"parts", json::array({json{{"id", "p"}, {"quantity", 3},
                                         {"contours", json::array({path_json(rect_path(0, 0, 40, 30)),
                                                                   path_json(rect_path(15, 10, 25, 20))})}}})},
             {"sheets", json::array({json{{"width", 200}, {"height", 100}}})}};
    const json r = cam_nest(req);
    REQUIRE(r["complete"] == true);
    Operation op = cut_op({});
    op.geometry["contours"] = r["sheets"][0]["contours"];
    op.comp_side = CompSide::Left;
    const GenResult g = generate(op, cut_ctx(MachineKind::Laser, 0.2));
    REQUIRE(g.ok);
    CHECK(g.path.cut_length > 3 * (140 + 40) * 0.99);
}

TEST_CASE("cut2d: holes before their outline, kerf outside/inside, part on the right") {
    const Path2 outline = rect_path(0, 0, 100, 60);
    const Path2 hole_a = rect_path(10, 10, 30, 30);
    const Path2 hole_b = rect_path(70, 20, 90, 40);
    Operation op = cut_op({outline, hole_a, hole_b});
    op.comp_side = CompSide::Left;
    const double kerf = 1.0;
    const GenResult g = generate(op, cut_ctx(MachineKind::Laser, kerf));
    REQUIRE(g.ok);
    // Head paths: the outline grown by kerf/2, the holes shrunk by kerf/2 (sharp
    // outside corners are rounded by the offset, so match on the straight sides).
    const std::vector<Path2> heads{rect_path(-0.5, -0.5, 100.5, 60.5), rect_path(10.5, 10.5, 29.5, 29.5),
                                   rect_path(70.5, 20.5, 89.5, 39.5)};
    std::vector<int> order;
    std::vector<Path2> traced(3);
    for (const Move& m : g.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        const int c = on_contour(m.to, heads, 1e-3);
        if (c < 0) continue;
        traced[static_cast<size_t>(c)].push_back({m.to.x, m.to.y});
        if (order.empty() || order.back() != c) order.push_back(c);
    }
    REQUIRE(order.size() == 3);
    CHECK(order.back() == 0);                      // the outline frees the part last
    CHECK(geo::signed_area(traced[0]) < 0);         // outline clockwise
    CHECK(geo::signed_area(traced[1]) > 0);         // holes counter-clockwise
    CHECK(geo::signed_area(traced[2]) > 0);
    // Every lead move runs through scrap: outside the part or inside a hole.
    for (const Move& m : g.path.moves) {
        if (m.kind != MoveKind::Lead) continue;
        const Vec2 p{m.to.x, m.to.y};
        const bool in_part = geo::point_in_polygon(p, outline) && !geo::point_in_polygon(p, hole_a) &&
                             !geo::point_in_polygon(p, hole_b);
        CHECK_FALSE(in_part);
    }
}

TEST_CASE("cut2d: parts inside holes are cut before the hole around them") {
    const Path2 frame = rect_path(0, 0, 100, 100);
    const Path2 window = rect_path(10, 10, 90, 90);
    const Path2 inner = rect_path(40, 40, 60, 60);
    Operation op = cut_op({frame, window, inner});
    op.comp_side = CompSide::Left;
    const GenResult g = generate(op, cut_ctx(MachineKind::Laser, 0.0));
    REQUIRE(g.ok);
    std::vector<int> order;
    for (const Move& m : g.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        const int c = on_contour(m.to, {frame, window, inner}, 1e-6);
        if (c >= 0 && (order.empty() || order.back() != c)) order.push_back(c);
    }
    REQUIRE(order.size() == 3);
    CHECK(order[0] == 2);
    CHECK(order[1] == 1);
    CHECK(order[2] == 0);
    // Travel goes low over scrap, but climbs to clearance when it crosses a cut loop.
    bool low = false, high = false;
    for (size_t k = 1; k < g.path.moves.size(); ++k) {
        const Move& m = g.path.moves[k];
        const Move& prev = g.path.moves[k - 1];
        if (m.kind != MoveKind::Rapid || std::hypot(m.to.x - prev.to.x, m.to.y - prev.to.y) < 1e-6) continue;
        if (std::fabs(m.to.z - 5) < 1e-9) low = true;
        if (std::fabs(m.to.z - 25) < 1e-9 && k > 2) high = true;
    }
    CHECK(low);
    CHECK(high);
}

TEST_CASE("cut2d: plasma small holes slow down, lead-ins shrink to fit") {
    const Path2 outline = rect_path(0, 0, 120, 80);
    Path2 hole;  // 12 mm round hole
    for (int k = 0; k < 48; ++k) {
        const double a = 2 * M_PI * k / 48;
        hole.push_back({60 + 6 * std::cos(a), 40 + 6 * std::sin(a)});
    }
    Operation op = cut_op({outline, hole});
    op.comp_side = CompSide::Left;
    op.lead_in.type = LeadType::Arc; op.lead_in.radius = 5; op.lead_in.angle = 90;
    const GenResult g = generate(op, cut_ctx(MachineKind::Plasma, 1.5));
    REQUIRE(g.ok);
    bool slow_hole = false, full_outline = false;
    for (const Move& m : g.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        const double r = std::hypot(m.to.x - 60, m.to.y - 40);
        if (r < 7 && std::fabs(m.feed - 2000 * 0.6) < 1e-6) slow_hole = true;
        if (r > 30 && std::fabs(m.feed - 2000) < 1e-6) full_outline = true;
    }
    CHECK(slow_hole);
    CHECK(full_outline);
    // The pierce inside the hole keeps a kerf of clearance from its edge.
    for (size_t k = 1; k < g.path.moves.size(); ++k) {
        const Move& m = g.path.moves[k];
        if (m.kind != MoveKind::Plunge || g.path.moves[k - 1].kind != MoveKind::Rapid) continue;
        const double r = std::hypot(m.to.x - 60, m.to.y - 40);
        if (r < 6) CHECK(r < 6 - 1.5 + 1e-6);
    }
}

TEST_CASE("cut2d: microjoints, overcut, corner slowdown") {
    Operation op = cut_op({rect_path(0, 0, 100, 50)});
    op.comp_side = CompSide::Left;
    op.lead_in.type = LeadType::None; op.lead_out.type = LeadType::None;
    op.extra["microjoint_count"] = 4;
    op.extra["microjoint_width"] = 1.0;
    op.extra["corner_feed_scale"] = 0.5;
    op.extra["corner_slow_distance"] = 2.0;
    GenResult g = generate(op, cut_ctx(MachineKind::Plasma, 0.0));
    REQUIRE(g.ok);
    int gaps = 0, dwells = 0, slow = 0;
    for (const Move& m : g.path.moves) {
        if (m.kind == MoveKind::Rapid && std::fabs(m.to.z - 1.5) < 1e-9) ++gaps;
        if (m.kind == MoveKind::Dwell) ++dwells;
        if (m.kind == MoveKind::Cut && std::fabs(m.feed - 1000) < 1e-6) ++slow;
    }
    CHECK(gaps == 4);
    CHECK(dwells == 5);          // first pierce + a re-pierce after every joint
    CHECK(slow >= 4);
    CHECK(xy_cut_length(g.path) == doctest::Approx(300 - 4).epsilon(1e-6));

    op.extra = json::object();
    op.extra["overcut"] = 3.0;
    g = generate(op, cut_ctx(MachineKind::Laser, 0.0));
    REQUIRE(g.ok);
    CHECK(xy_cut_length(g.path) == doctest::Approx(303).epsilon(1e-6));
}

TEST_CASE("cut2d: marking pass runs open paths first at mark power") {
    Operation op = cut_op({rect_path(0, 0, 60, 40)});
    op.geometry["open_paths"] = json::array({json::array({json::array({10, 10}), json::array({30, 10}),
                                                          json::array({30, 25})})});
    op.extra["etch_open_paths"] = true;
    op.extra["etch_feed"] = 6000;
    op.extra["mark_power"] = 0.15;
    op.power = 0.8;
    const OpContext ctx = cut_ctx(MachineKind::Laser, 0.1);
    const GenResult g = generate(op, ctx);
    REQUIRE(g.ok);
    bool seen_cut = false, mark_after_cut = false;
    int marks = 0;
    for (const Move& m : g.path.moves) {
        if (m.kind != MoveKind::Cut && m.kind != MoveKind::Lead) continue;
        if (m.mark) { ++marks; CHECK(m.feed == doctest::Approx(6000)); if (seen_cut) mark_after_cut = true; }
        else seen_cut = true;
    }
    CHECK(marks == 2);
    CHECK_FALSE(mark_after_cut);
    Setup su = head_setup(MachineKind::Laser, op);
    Tool head; head.number = 1; head.type = ToolType::LaserHead;
    ToolLibrary lib; lib.tools = {head};
    const PostResult p = post_setup(su, lib, "grbl_laser", {g.path});
    REQUIRE(p.ok);
    CHECK(p.gcode.find("M4 S150") != std::string::npos);
    CHECK(p.gcode.find("M4 S800") != std::string::npos);
    CHECK(p.gcode.find("M4 S150") < p.gcode.find("M4 S800"));
    CHECK(p.gcode.find(" Z") == std::string::npos);     // laser mode: no Z words
    // Plasma marking needs a marking tool; a dialect without one refuses.
    Setup ps = head_setup(MachineKind::Plasma, op);
    const GenResult gp = generate(op, cut_ctx(MachineKind::Plasma, 1.0));
    REQUIRE(gp.ok);
    const PostResult refused = post_setup(ps, lib, "mach3_plasma", {gp.path});
    CHECK_FALSE(refused.ok);
    const PostResult scribed = post_setup(ps, lib, "qtplasmac", {gp.path});
    REQUIRE(scribed.ok);
    CHECK(scribed.gcode.find("M3 $1 S1") < scribed.gcode.find("M3 $0 S1"));
}

TEST_CASE("post: QtPlasmaC leaves height and pierce to the controller") {
    Operation op = cut_op({rect_path(0, 0, 50, 30), rect_path(20, 10, 30, 20)});
    op.comp_side = CompSide::Left;
    op.extra["plasma_material"] = 3;
    const GenResult g = generate(op, cut_ctx(MachineKind::Plasma, 1.2));
    REQUIRE(g.ok);
    Setup su = head_setup(MachineKind::Plasma, op);
    Tool torch; torch.number = 1; torch.type = ToolType::PlasmaTorch;
    ToolLibrary lib; lib.tools = {torch};
    const PostResult r = post_setup(su, lib, "qtplasmac", {g.path});
    REQUIRE(r.ok);
    CHECK(count_of(r.gcode, "M3 $0 S1") == 2);
    CHECK(count_of(r.gcode, "M5 $0") == 2);
    CHECK(r.gcode.find("M190 P3\nM66 P3 L3 Q1") != std::string::npos);
    CHECK(r.gcode.find("G64 P0.1") != std::string::npos);
    CHECK(r.gcode.find(" Z") == std::string::npos);
    CHECK(r.gcode.find("G4 P") == std::string::npos);
    CHECK(r.gcode.find("\nM6\n") == std::string::npos);
    CHECK(r.gcode.find("M5 $-1") != std::string::npos);

    Job job; job.name = "plasma"; job.tools = lib; job.setups = {su};
    const json audit = audit_program(job, r.gcode, "qtplasmac", su.machine, {}, "supplied");
    CHECK(audit["ok"] == true);

    // A plasma dialect does not drive a laser, and no cut-head dialect drives a mill.
    Setup laser = head_setup(MachineKind::Laser, op);
    CHECK(post_setup(laser, lib, "qtplasmac", {g.path}).error.rfind("post_dialect_process_mismatch", 0) == 0);
    Setup mill = head_setup(MachineKind::Mill3, op);
    CHECK(post_setup(mill, lib, "waterjet", {g.path}).error.rfind("post_dialect_requires_cut_head", 0) == 0);
}

TEST_CASE("post: Mach3 plasma fires after the descent and dwells once per pierce") {
    Operation op = cut_op({rect_path(0, 0, 50, 30), rect_path(20, 10, 30, 20)});
    op.comp_side = CompSide::Left;
    const GenResult g = generate(op, cut_ctx(MachineKind::Plasma, 1.2));
    REQUIRE(g.ok);
    Setup su = head_setup(MachineKind::Plasma, op);
    Tool torch; torch.number = 1; torch.type = ToolType::PlasmaTorch;
    ToolLibrary lib; lib.tools = {torch};
    const PostResult r = post_setup(su, lib, "mach3_plasma", {g.path});
    REQUIRE(r.ok);
    CHECK(count_of(r.gcode, "\nM3\n") == 2);
    CHECK(count_of(r.gcode, "G4 P") == 2);
    const size_t plunge = r.gcode.find("Z3.500");
    const size_t fire = r.gcode.find("\nM3\n");
    REQUIRE(plunge != std::string::npos);
    CHECK(plunge < fire);                                   // torch fires at pierce height
    CHECK(fire < r.gcode.find("Z1.500"));                   // then settles to cut height
}

TEST_CASE("post: waterjet gates jet and abrasive; overrides retarget the valves") {
    Operation op = cut_op({rect_path(0, 0, 50, 30)});
    op.comp_side = CompSide::Left;
    OpContext ctx = cut_ctx(MachineKind::Waterjet, 0.8);
    ctx.tool.type = ToolType::WaterjetHead;
    const GenResult g = generate(op, ctx);
    REQUIRE(g.ok);
    Setup su = head_setup(MachineKind::Waterjet, op);
    Tool jet; jet.number = 1; jet.type = ToolType::WaterjetHead;
    ToolLibrary lib; lib.tools = {jet};
    PostResult r = post_setup(su, lib, "waterjet", {g.path});
    REQUIRE(r.ok);
    CHECK(r.gcode.find("M3\nM8\n") != std::string::npos);
    CHECK(r.gcode.find("M9\nM5\n") != std::string::npos);
    PostOptions opt;
    opt.overrides = json{{"torch_on", "M7"}, {"torch_off", "M9"}};
    r = post_setup(su, lib, "waterjet", {g.path}, opt);
    REQUIRE(r.ok);
    CHECK(r.gcode.find("\nM7\n") != std::string::npos);
    CHECK(r.gcode.find("M3\nM8") == std::string::npos);
}
