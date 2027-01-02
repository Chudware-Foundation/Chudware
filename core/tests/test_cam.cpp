// Unit tests for the CAM suite (chudware::cam). OCCT-free; links chudware_cam
// (+ Clipper2 + miniz). Grows with each CAM wave: model serialization, geometry
// (offset/boolean/pocket/raster), feeds, operation generators, post, sim.
#include <doctest/doctest.h>
#include "util/source_paths.h"

#include <cmath>
#include <cctype>
#include <chrono>
#include <clocale>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fstream>
#include <limits>
#include <random>
#include <sstream>
#include <filesystem>
#include <functional>

#include "cam/geometry.h"
#include "cam/feeds.h"
#include "cam/operations.h"
#include "cam/heightfield.h"
#include "cam/post.h"
#include "cam/stock_sim.h"
#include "cam/session.h"
#include "cam/model.h"
#include "doc/byte_budget.h"

#include <miniz.h>
using namespace chudware::cam;

namespace {
Region square(double cx, double cy, double half) {
    Region r;
    r.outer = {{cx - half, cy - half}, {cx + half, cy - half},
               {cx + half, cy + half}, {cx - half, cy + half}};
    return r;
}
}  // namespace

TEST_CASE("model: enum string round-trips") {
    CHECK(std::string(to_string(OpType::Pocket2D)) == "pocket2d");
    CHECK(op_type_from_string("adaptive2d") == OpType::Adaptive2D);
    CHECK(op_type_from_string("turn_thread") == OpType::TurnThread);
    CHECK(std::string(to_string(ToolType::EndmillBall)) == "endmill_ball");
    CHECK(tool_type_from_string("plasma_torch") == ToolType::PlasmaTorch);
    CHECK(std::string(to_string(MachineKind::Waterjet)) == "waterjet");
    CHECK(tool_class(ToolType::Drill) == "drill");
    CHECK(tool_class(ToolType::Tap) == "tap");
    CHECK(tool_class(ToolType::EndmillFlat) == "endmill");
    // unknown -> default (never crash)
    CHECK(op_type_from_string("nonsense") == OpType::Contour2D);
}

TEST_CASE("model: job/setup/operation JSON round-trip") {
    Job j;
    j.name = "Bracket";
    j.post = "fanuc";
    Tool t;
    t.number = 3;
    t.type = ToolType::EndmillBull;
    t.diameter = 8;
    t.corner_radius = 1.0;
    t.flutes = 4;
    j.tools.tools.push_back(t);

    Setup s;
    s.name = "Op1";
    s.machine.kind = MachineKind::Mill3;
    s.stock.type = StockType::BoxOffset;
    s.stock.off_ztop = 1.0;
    Operation op;
    op.id = "op1";
    op.type = OpType::Pocket2D;
    op.tool_number = 3;
    op.stepover = 3.2;
    op.stepdown = 2.0;
    op.heights.bottom = -10;
    op.direction = CutDirection::Climb;
    op.lead_in.type = LeadType::Arc;
    op.geometry = {{"regions", json::array()}};
    s.operations.push_back(op);
    j.setups.push_back(s);

    json doc = j.to_json();
    Job back = Job::from_json(doc);
    CHECK(back.name == "Bracket");
    CHECK(back.post == "fanuc");
    REQUIRE(back.tools.tools.size() == 1);
    CHECK(back.tools.tools[0].number == 3);
    CHECK(back.tools.tools[0].type == ToolType::EndmillBull);
    CHECK(back.tools.tools[0].corner_radius == doctest::Approx(1.0));
    REQUIRE(back.setups.size() == 1);
    REQUIRE(back.setups[0].operations.size() == 1);
    const Operation& o = back.setups[0].operations[0];
    CHECK(o.type == OpType::Pocket2D);
    CHECK(o.stepover == doctest::Approx(3.2));
    CHECK(o.heights.bottom == doctest::Approx(-10));
    CHECK(o.direction == CutDirection::Climb);
    CHECK(o.lead_in.type == LeadType::Arc);
    // idempotent: re-serialize equals
    CHECK(back.to_json() == doc);
}

TEST_CASE("geo: signed area + orientation + containment") {
    Region r = square(0, 0, 10);  // 20x20, CCW
    CHECK(geo::signed_area(r.outer) > 0);
    CHECK(geo::is_ccw(r.outer));
    CHECK(geo::area(r.outer) == doctest::Approx(400.0));
    CHECK(geo::point_in_polygon({0, 0}, r.outer));
    CHECK_FALSE(geo::point_in_polygon({100, 0}, r.outer));
    // region with a hole
    r.holes.push_back(square(0, 0, 3).outer);  // 6x6 hole
    CHECK(geo::region_area(r) == doctest::Approx(400.0 - 36.0));
    CHECK_FALSE(geo::point_in_region({0, 0}, r));  // inside hole = not in region
    CHECK(geo::point_in_region({8, 0}, r));
}

TEST_CASE("geo: a region index answers exactly like the plain test, on edges and corners too") {
    std::mt19937 rng(7);
    const auto pick = [&](double lo, double hi) { return std::uniform_real_distribution<double>(lo, hi)(rng); };
    const double inf = std::numeric_limits<double>::infinity();
    int inside = 0, outside = 0;
    for (int round = 0; round < 60; ++round) {
        std::vector<Region> regions;
        for (int k = 0; k <= round % 3; ++k) {
            Region r = square(70 * k, 0, 30);
            for (int h = 0; h < round; ++h) {
                // Turned, snapped, overlapping, and some across or beyond the outer loop.
                const double x = 70 * k + pick(-32, 32), y = pick(-32, 32), size = pick(0.2, 5), turn = pick(0, 2);
                Path2 loop;
                for (int i = 0; i < 3 + h % 6; ++i) {
                    const double t = turn + 2 * 3.14159265358979323846 * i / (3 + h % 6);
                    Vec2 v{x + size * std::cos(t), y + size * std::sin(t)};
                    if (h % 2) v = {std::round(v.x), std::round(v.y)};
                    loop.push_back(v);
                }
                r.holes.push_back(loop);
            }
            regions.push_back(r);
        }
        const geo::RegionIndex index(regions);
        const auto same = [&](const Vec2& p) {
            bool want = false;
            for (const Region& r : regions) want = want || geo::point_in_region(p, r);
            ++(want ? inside : outside);
            return index.contains(p) == want;
        };
        bool all = true;
        for (const Region& r : regions) {
            std::vector<Path2> loops = r.holes;
            loops.push_back(r.outer);
            for (const Path2& loop : loops)
                for (size_t i = 0; i < loop.size(); ++i) {
                    const Vec2 &a = loop[i], &b = loop[(i + 1) % loop.size()];
                    for (const Vec2& p : {a, Vec2{(a.x + b.x) / 2, (a.y + b.y) / 2}, Vec2{pick(-35, 180), a.y}, Vec2{a.x, pick(-35, 35)}})
                        for (const double x : {std::nextafter(p.x, -inf), p.x, std::nextafter(p.x, inf)})
                            for (const double y : {std::nextafter(p.y, -inf), p.y, std::nextafter(p.y, inf)})
                                all = same({x, y}) && all;
                }
        }
        for (int i = 0; i < 300; ++i) all = same({pick(-40, 180), pick(-40, 40)}) && all;
        CHECK(all);
    }
    CHECK(inside > 10000);
    CHECK(outside > 10000);
    CHECK_FALSE(geo::RegionIndex({}).contains({0, 0}));
}

TEST_CASE("geo: offset grows and shrinks a square") {
    Region r = square(0, 0, 10);  // 20x20
    auto grown = geo::offset_region(r, 2.0);     // 24x24 (rounded corners)
    REQUIRE(grown.size() == 1);
    CHECK(geo::region_area(grown[0]) > 400.0);
    CHECK(geo::region_area(grown[0]) == doctest::Approx(24.0 * 24.0).epsilon(0.02));
    auto shrunk = geo::offset_region(r, -2.0);   // 16x16
    REQUIRE(shrunk.size() == 1);
    CHECK(geo::region_area(shrunk[0]) == doctest::Approx(16.0 * 16.0).epsilon(0.01));
    // over-shrink collapses to nothing
    auto gone = geo::offset_region(r, -50.0);
    CHECK(gone.empty());
}

TEST_CASE("geo: offset preserves a hole (inset grows the island)") {
    Region r = square(0, 0, 20);          // 40x40
    r.holes.push_back(square(0, 0, 5).outer);  // 10x10 island
    auto inset = geo::offset_region(r, -2.0);  // outer 36x36, hole 14x14
    REQUIRE(inset.size() == 1);
    REQUIRE(inset[0].holes.size() == 1);
    CHECK(geo::area(inset[0].outer) == doctest::Approx(36.0 * 36.0).epsilon(0.02));
    CHECK(geo::area(inset[0].holes[0]) == doctest::Approx(14.0 * 14.0).epsilon(0.05));
}

TEST_CASE("geo: boolean difference cuts a notch") {
    Region a = square(0, 0, 10);          // 20x20
    Region b = square(10, 0, 5);          // 10x10 straddling the right edge
    auto res = geo::boolean_op(geo::ClipOp::Difference, {a}, {b}, false);
    REQUIRE(res.size() == 1);
    // removed the 5x10 overlap (50 mm^2) from 400
    CHECK(geo::region_area(res[0]) == doctest::Approx(400.0 - 50.0).epsilon(0.01));
}

TEST_CASE("geo: pocket offsets clear a square inward") {
    Region r = square(0, 0, 20);   // 40x40
    double tool_r = 3.0, stepover = 4.0;
    auto levels = geo::pocket_offsets(r, tool_r, stepover, 0.0);
    REQUIRE(levels.size() >= 3);
    // first level is inset by tool_r -> ~34x34 perimeter loop
    REQUIRE(!levels.front().empty());
    CHECK(geo::area(levels.front()[0]) == doctest::Approx(34.0 * 34.0).epsilon(0.05));
    // levels shrink monotonically
    double prev = 1e18;
    for (auto& lv : levels) {
        REQUIRE(!lv.empty());
        double a = geo::area(lv[0]);
        CHECK(a < prev);
        prev = a;
    }
}

TEST_CASE("geo: raster fill covers a square with correct spacing") {
    Region r = square(0, 0, 10);  // 20x20
    auto strokes = geo::raster_fill({r}, 2.0, 0.0, true);
    REQUIRE(strokes.size() >= 8);   // ~20/2 rows
    // every stroke spans roughly the full width (20mm) at y inside the square
    for (auto& s : strokes) {
        REQUIRE(s.size() == 2);
        double w = std::hypot(s[1].x - s[0].x, s[1].y - s[0].y);
        CHECK(w == doctest::Approx(20.0).epsilon(0.001));
    }
}

TEST_CASE("geo: raster fill skips an island hole") {
    Region r = square(0, 0, 20);            // 40x40
    r.holes.push_back(square(0, 0, 10).outer);  // 20x20 hole in the middle
    auto strokes = geo::raster_fill({r}, 2.0, 0.0, true);
    REQUIRE(!strokes.empty());
    // a scan line through the middle must be split into two strokes by the island
    int split_rows = 0;
    for (auto& s : strokes)
        if (std::fabs(s[0].y) < 6.0) ++split_rows;  // rows crossing the hole band
    CHECK(split_rows >= 2);
}

TEST_CASE("geo: open offset makes a kerf ribbon") {
    Path2 line = {{0, 0}, {20, 0}};
    auto ribbons = geo::offset_open({line}, 1.0, geo::JoinType::Round, true);
    REQUIRE(ribbons.size() == 1);
    // a 20mm line offset by 1mm both sides + round caps ~ area 2*20 + pi*1^2
    CHECK(geo::area(ribbons[0]) == doctest::Approx(40.0 + M_PI).epsilon(0.1));
}

TEST_CASE("feeds: aluminum endmill gives sane rpm/feed") {
    Machine m;  // 24000 rpm, 10000 mm/min default
    Tool t;
    t.type = ToolType::EndmillFlat;
    t.diameter = 6;
    t.flutes = 3;
    t.tool_material = "carbide";
    Operation op;
    op.type = OpType::Contour2D;
    Feeds f = compute_feeds(m, t, op, "aluminum");
    // 900 SFM, 6mm -> ~14500 rpm (clamped to 24000) ; 3 flutes * ~0.06 fz
    CHECK(f.rpm > 10000.0);
    CHECK(f.rpm <= 24000.0);
    CHECK(f.feed > 1000.0);
    CHECK(f.feed <= 10000.0);   // machine feed clamp
    CHECK(f.plunge > 0.0);
    CHECK(f.plunge < f.feed);
    CHECK(f.stepover == doctest::Approx(0.45 * 6.0));
    CHECK(f.stepdown == doctest::Approx(1.0 * 6.0));
}

TEST_CASE("feeds: steel runs slower than aluminum") {
    Machine m;
    Tool t; t.diameter = 6; t.flutes = 3;
    Operation op; op.type = OpType::Pocket2D;
    Feeds al = compute_feeds(m, t, op, "aluminum");
    Feeds st = compute_feeds(m, t, op, "steel_mild");
    CHECK(st.rpm < al.rpm);
    CHECK(st.sfm < al.sfm);
}

TEST_CASE("feeds: HSS tool is slower than carbide") {
    Machine m;
    Tool carbide; carbide.diameter = 6; carbide.flutes = 2; carbide.tool_material = "carbide";
    Tool hss = carbide; hss.tool_material = "hss";
    Operation op; op.type = OpType::Contour2D;
    Feeds c = compute_feeds(m, carbide, op, "steel_mild");
    Feeds h = compute_feeds(m, hss, op, "steel_mild");
    CHECK(h.rpm < c.rpm);
}

TEST_CASE("feeds: merge_cam overwrites only the feeds fields, preserves identity") {
    CuttingDB db;
    json cam;
    cam["id"] = "aluminum";
    cam["sfm_mill"] = 1234.0;   // only this feeds field supplied
    json reg;
    reg["materials"]["some_registry_alloy"]["cam"] = cam;
    db.merge_cam(reg);
    const MaterialData* m = db.find("aluminum");
    REQUIRE(m != nullptr);
    CHECK(m->sfm_mill == doctest::Approx(1234.0));   // overwritten
    CHECK(m->sfm_drill == doctest::Approx(300.0));   // untouched (stays in-code)
    CHECK(m->name == "Aluminum 6061");               // identity preserved
    CHECK(m->group == "nonferrous");
    CHECK(m->density_g_cm3 == doctest::Approx(2.70));
    // A cam.id with no in-code row is skipped (no phantom row added).
    json reg2;
    reg2["materials"]["x"]["cam"] = json{{"id", "no_such_group"}, {"sfm_mill", 5.0}};
    size_t before = db.material_ids().size();
    db.merge_cam(reg2);
    CHECK(db.material_ids().size() == before);
}

TEST_CASE("feeds: registry cam fold-in reproduces the in-code table byte-identically") {
    std::ifstream fh(chudware::source::materialsRegistry);
    REQUIRE_MESSAGE(fh.good(), "registry.json not found in core/data/materials");
    json doc = json::parse(fh, nullptr, /*allow_exceptions=*/false);
    REQUIRE_FALSE(doc.is_discarded());

    // Guard against a silent empty-merge false-pass: the registry must actually carry cam sections.
    int folded = 0;
    for (auto it = doc["materials"].begin(); it != doc["materials"].end(); ++it)
        if (it.value().is_object() && it.value().contains("cam")) ++folded;
    CHECK(folded == 14);

    CuttingDB pure;              // in-code baseline
    CuttingDB merged;           // in-code + registry cam fold-in
    merged.merge_cam(doc);

    CHECK(pure.material_ids() == merged.material_ids());
    for (const auto& id : pure.material_ids()) {
        const MaterialData* a = pure.find(id);
        const MaterialData* b = merged.find(id);
        REQUIRE(a != nullptr);
        REQUIRE(b != nullptr);
        // All 14 fields compared via JSON (feeds + identity) — a defaulted mismatch cannot slip.
        CHECK(a->to_json() == b->to_json());
    }
}

TEST_CASE("feeds: rigid tap feed equals rpm times pitch") {
    Machine m;
    Tool tap; tap.type = ToolType::Tap; tap.diameter = 5; tap.thread_pitch = 0.8;
    Operation op; op.type = OpType::Drill; op.cycle = "rigidtap";
    Feeds f = compute_feeds(m, tap, op, "aluminum");
    CHECK(f.feed == doctest::Approx(f.rpm * 0.8).epsilon(0.001));
}

TEST_CASE("feeds: laser cut feed scales down with thickness, no spindle") {
    Machine m; m.kind = MachineKind::Laser;
    Tool head; head.type = ToolType::LaserHead;
    Operation thin; thin.type = OpType::Cut2D; thin.heights.top = 0; thin.heights.bottom = -1;
    Operation thick; thick.type = OpType::Cut2D; thick.heights.top = 0; thick.heights.bottom = -10;
    Feeds ft = compute_feeds(m, head, thin, "steel_mild");
    Feeds fk = compute_feeds(m, head, thick, "steel_mild");
    CHECK(ft.rpm == 0.0);
    CHECK(fk.feed < ft.feed);   // 10mm cuts slower than 1mm
}

TEST_CASE("feeds: user override on op is preserved by apply_feeds") {
    Machine m;
    Tool t; t.diameter = 6; t.flutes = 3;
    Operation op; op.type = OpType::Contour2D;
    op.rpm = 12000;          // user pinned rpm
    op.feed = 0;             // let it resolve
    Feeds f = compute_feeds(m, t, op, "aluminum");
    apply_feeds(op, f);
    CHECK(op.rpm == 12000);          // preserved
    CHECK(op.feed == doctest::Approx(f.feed));  // filled
}

TEST_CASE("feeds: cutting DB has the expected materials + merge works") {
    const CuttingDB& db = CuttingDB::builtin();
    CHECK(db.find("aluminum") != nullptr);
    CHECK(db.find("titanium") != nullptr);
    CHECK(db.find("stainless_304") != nullptr);
    CHECK(db.find("nonexistent") == nullptr);
    CHECK(db.material_ids().size() >= 20);
    CuttingDB custom;
    custom.merge(json{{"materials", json::array({json{{"id", "unobtanium"}, {"sfm_mill", 50}}})}});
    REQUIRE(custom.find("unobtanium") != nullptr);
    CHECK(custom.find("unobtanium")->sfm_mill == doctest::Approx(50));
    // override existing
    custom.merge(json{{"materials", json::array({json{{"id", "aluminum"}, {"sfm_mill", 1234}}})}});
    CHECK(custom.find("aluminum")->sfm_mill == doctest::Approx(1234));
}

// ── operation generator tests ───────────────────────────────────────────────
namespace {
OpContext mill_ctx(double tool_dia = 6.0, ToolType tt = ToolType::EndmillFlat) {
    OpContext c;
    c.machine.kind = MachineKind::Mill3;
    c.material_id = "aluminum";
    c.tool.number = 1;
    c.tool.type = tt;
    c.tool.diameter = tool_dia;
    c.tool.flutes = 3;
    c.stock.type = StockType::Box;
    c.stock.min = {-25, -25, -10};
    c.stock.max = {25, 25, 0};
    return c;
}
void path_xy_bounds(const Toolpath& tp, Vec2& lo, Vec2& hi) {
    lo = {1e300, 1e300}; hi = {-1e300, -1e300};
    for (auto& m : tp.moves) {
        lo.x = std::min(lo.x, m.to.x); lo.y = std::min(lo.y, m.to.y);
        hi.x = std::max(hi.x, m.to.x); hi.y = std::max(hi.y, m.to.y);
    }
}
int count_kind(const Toolpath& tp, MoveKind k) {
    int n = 0; for (auto& m : tp.moves) if (m.kind == k) ++n; return n;
}
}  // namespace

TEST_CASE("op: contour offsets outside by tool radius") {
    OpContext ctx = mill_ctx(6.0);
    Operation op;
    op.id = "c1";
    op.type = OpType::Contour2D;
    op.comp_side = CompSide::Left;          // tool outside the boundary
    op.heights.top = 0; op.heights.bottom = -5; op.stepdown = 2.5;
    op.geometry["regions"] = json::array({to_json(square(0, 0, 10))});  // 20x20
    GenResult r = gen_contour2d(op, ctx);
    REQUIRE(r.ok);
    CHECK(r.path.cut_length > 0);
    CHECK(count_kind(r.path, MoveKind::Cut) > 0);
    Vec2 lo, hi; path_xy_bounds(r.path, lo, hi);
    // outside offset by r=3 -> ~26x26 envelope
    CHECK(hi.x == doctest::Approx(13.0).epsilon(0.05));
    CHECK(lo.x == doctest::Approx(-13.0).epsilon(0.05));
    // multi-depth: 5mm / 2.5 stepdown -> 2 levels, so loop cut twice
    CHECK(count_kind(r.path, MoveKind::Plunge) >= 2);
}

TEST_CASE("op: contour feeds resolved from material when unset") {
    OpContext ctx = mill_ctx(6.0);
    Operation op;
    op.type = OpType::Contour2D;
    op.heights.top = 0; op.heights.bottom = -2;
    op.geometry["regions"] = json::array({to_json(square(0, 0, 10))});
    GenResult r = gen_contour2d(op, ctx);
    REQUIRE(r.ok);
    // a cut move must carry a nonzero feed (resolved)
    bool any_feed = false;
    for (auto& m : r.path.moves) if (m.kind == MoveKind::Cut && m.feed > 0) any_feed = true;
    CHECK(any_feed);
    CHECK(r.path.cycle_time_s > 0);
}

TEST_CASE("op: pocket clears inside the region and stays in bounds") {
    OpContext ctx = mill_ctx(6.0);
    Operation op;
    op.id = "p1";
    op.type = OpType::Pocket2D;
    op.heights.top = 0; op.heights.bottom = -4; op.stepdown = 2.0;
    op.stepover = 3.0;
    op.geometry["regions"] = json::array({to_json(square(0, 0, 20))});  // 40x40
    GenResult r = gen_pocket2d(op, ctx);
    REQUIRE(r.ok);
    CHECK(r.path.cut_length > 0);
    // every CUT move stays inside the machinable area (region inset by r): |xy|<=17
    for (auto& m : r.path.moves)
        if (m.kind == MoveKind::Cut) {
            CHECK(std::fabs(m.to.x) <= 17.001);
            CHECK(std::fabs(m.to.y) <= 17.001);
        }
}

TEST_CASE("op: pocket respects an island hole") {
    OpContext ctx = mill_ctx(6.0);
    Region reg = square(0, 0, 20);
    reg.holes.push_back(square(0, 0, 6).outer);  // 12x12 island
    Operation op;
    op.type = OpType::Pocket2D;
    op.heights.top = 0; op.heights.bottom = -3; op.stepover = 3.0;
    op.geometry["regions"] = json::array({to_json(reg)});
    GenResult r = gen_pocket2d(op, ctx);
    REQUIRE(r.ok);
    // no cut move should land deep inside the island (island grown by tool r=3 -> |xy|<3)
    for (auto& m : r.path.moves)
        if (m.kind == MoveKind::Cut) {
            bool deep_in_island = (std::fabs(m.to.x) < 2.5) && (std::fabs(m.to.y) < 2.5);
            CHECK_FALSE(deep_in_island);
        }
}

TEST_CASE("op: facing rasters across the stock") {
    OpContext ctx = mill_ctx(10.0, ToolType::FaceMill);
    Operation op;
    op.type = OpType::Face;
    op.heights.top = 0; op.heights.bottom = -0.5;
    op.stepover = 6.0;
    GenResult r = gen_face(op, ctx);
    REQUIRE(r.ok);
    CHECK(r.path.cut_length > 0);
    CHECK(count_kind(r.path, MoveKind::Cut) >= 6);
}

TEST_CASE("op: drilling cycles produce moves per hole; peck pecks") {
    OpContext ctx = mill_ctx(5.0, ToolType::Drill);
    json pts = json::array({json::array({0, 0, 0}), json::array({10, 0, 0}), json::array({20, 0, 0})});
    Operation simple;
    simple.type = OpType::Drill; simple.cycle = "drill";
    simple.heights.top = 0; simple.heights.bottom = -10; simple.heights.retract = 2;
    simple.geometry["points"] = pts;
    GenResult rs = gen_drill(simple, ctx);
    REQUIRE(rs.ok);
    CHECK(count_kind(rs.path, MoveKind::Plunge) == 3);   // one plunge per hole

    Operation peck = simple;
    peck.cycle = "peck"; peck.peck = 2.0;                 // 10mm / 2mm -> 5 pecks/hole
    GenResult rp = gen_drill(peck, ctx);
    REQUIRE(rp.ok);
    CHECK(count_kind(rp.path, MoveKind::Plunge) > count_kind(rs.path, MoveKind::Plunge));
}

TEST_CASE("op: engrave follows a V-bit groove at width-derived depth") {
    OpContext ctx = mill_ctx(6.0, ToolType::VBit);
    ctx.tool.tip_angle = 60;
    Operation op;
    op.type = OpType::Engrave;
    op.heights.top = 0; op.heights.bottom = -5;
    op.extra["width"] = 1.0;             // 1mm groove -> depth = 0.5/tan(30) ~= 0.866
    op.geometry["contours"] = json::array({json::array({json::array({-10, 0}), json::array({10, 0})})});
    GenResult r = gen_engrave(op, ctx);
    REQUIRE(r.ok);
    double minz = 1e9;
    for (auto& m : r.path.moves) if (m.kind == MoveKind::Cut) minz = std::min(minz, m.to.z);
    CHECK(minz == doctest::Approx(-0.866).epsilon(0.05));
}

TEST_CASE("op: adaptive uses small engagement, helical entry, deep cut") {
    OpContext ctx = mill_ctx(6.0);
    Operation op;
    op.type = OpType::Adaptive2D;
    op.heights.top = 0; op.heights.bottom = -12;   // deep
    op.geometry["regions"] = json::array({to_json(square(0, 0, 20))});
    GenResult r = gen_adaptive2d(op, ctx);
    REQUIRE(r.ok);
    CHECK(r.path.cut_length > 0);
    // helical entry => many cut moves changing Z before reaching depth
    CHECK(count_kind(r.path, MoveKind::Cut) > 20);
}

TEST_CASE("op: generate() dispatch + suppressed + not-yet-wired") {
    OpContext ctx = mill_ctx(6.0);
    Operation op;
    op.type = OpType::Contour2D;
    op.heights.bottom = -2;
    op.geometry["regions"] = json::array({to_json(square(0, 0, 10))});
    CHECK(generate(op, ctx).ok);
    Operation sup = op; sup.suppressed = true;
    CHECK(generate(sup, ctx).ok);            // suppressed -> ok, no path
    Operation turn; turn.type = OpType::TurnRough;   // wired, but no profile geometry
    CHECK_FALSE(generate(turn, ctx).ok);             // -> fails cleanly (no profile)
}

// ── 3D / turning / cutting generator tests (Phase 3) ─────────────────────────
namespace {
// A flat plane at z=h over [-s,s]^2 (two triangles).
TriMesh plane_mesh(double h, double s) {
    TriMesh m;
    m.verts = {{-s, -s, h}, {s, -s, h}, {s, s, h}, {-s, s, h}};
    m.tris = {{0, 1, 2}, {0, 2, 3}};
    return m;
}
// A square pyramid: apex (0,0,ap), base [-s,s]^2 at z=0 (4 side triangles).
TriMesh pyramid_mesh(double s, double ap) {
    TriMesh m;
    m.verts = {{-s, -s, 0}, {s, -s, 0}, {s, s, 0}, {-s, s, 0}, {0, 0, ap}};
    m.tris = {{0, 1, 4}, {1, 2, 4}, {2, 3, 4}, {3, 0, 4}};
    return m;
}
double min_cut_z(const Toolpath& tp) {
    double z = 1e9;
    for (auto& m : tp.moves) if (m.kind == MoveKind::Cut || m.kind == MoveKind::Plunge) z = std::min(z, m.to.z);
    return z;
}
}  // namespace

TEST_CASE("heightfield: flat plane samples + flat-tool drop") {
    HeightField hf = HeightField::from_mesh(plane_mesh(3.0, 10.0), 0.5, 0.0, -10.0);
    CHECK(hf.nx() > 0);
    CHECK(hf.height_at(0, 0) == doctest::Approx(3.0).epsilon(0.01));
    CHECK(hf.drop_tool(0, 0, 3.0, 0.0, 0.5) == doctest::Approx(3.0).epsilon(0.02));
}

TEST_CASE("heightfield: pyramid drop never gouges + center highest") {
    TriMesh py = pyramid_mesh(10.0, 8.0);
    HeightField hf = HeightField::from_mesh(py, 0.5, 0.0, 0.0);
    double zc = hf.drop_tool(0, 0, 0.0, 0.0, 0.5);   // tiny tool at apex
    double ze = hf.drop_tool(8, 0, 0.0, 0.0, 0.5);   // near edge
    CHECK(zc > ze);
    CHECK(zc == doctest::Approx(8.0).epsilon(0.1));
    // a ball tool centered at apex must ride ABOVE the surface height there (no gouge)
    double zball = hf.drop_tool(0, 0, 3.0, 3.0, 0.5);
    CHECK(zball >= hf.height_at(0, 0) - 0.05);
}

TEST_CASE("heightfield: waterline sections of a pyramid shrink with height") {
    TriMesh py = pyramid_mesh(10.0, 8.0);
    auto secs = waterline_sections(py, {2.0, 6.0}, 0.05);
    REQUIRE(secs.size() == 2);
    REQUIRE(!secs[0].empty());
    REQUIRE(!secs[1].empty());
    // section at z=6 is smaller than at z=2
    CHECK(geo::area(secs[1][0]) < geo::area(secs[0][0]));
}

TEST_CASE("op3d: parallel finish follows the surface without gouging") {
    OpContext ctx = mill_ctx(4.0, ToolType::EndmillBall);
    ctx.tool.corner_radius = 2.0;
    Operation op;
    op.type = OpType::Parallel3D;
    op.heights.top = 8; op.heights.bottom = 0; op.stepover = 1.0;
    op.geometry["mesh"] = to_json(pyramid_mesh(10.0, 8.0));
    GenResult r = gen_parallel3d(op, ctx);
    REQUIRE(r.ok);
    CHECK(r.path.cut_length > 0);
    CHECK(count_kind(r.path, MoveKind::Cut) > 20);
    CHECK(min_cut_z(r.path) >= -0.1);   // never below the base
}

TEST_CASE("op3d: waterline + roughing + scallop + spiral produce paths") {
    OpContext ctx = mill_ctx(4.0, ToolType::EndmillBall);
    ctx.tool.corner_radius = 2.0;
    auto mk = [&](OpType t) {
        Operation op;
        op.type = t;
        op.heights.top = 8; op.heights.bottom = 0; op.stepover = 1.5; op.stepdown = 2.0;
        op.geometry["mesh"] = to_json(pyramid_mesh(10.0, 8.0));
        return generate(op, ctx);
    };
    for (OpType t : {OpType::Contour3D, OpType::Pocket3D, OpType::Scallop3D,
                     OpType::SpiralFinish3D, OpType::Radial3D, OpType::AdaptiveClear3D}) {
        GenResult r = mk(t);
        CHECK(r.ok);
        CHECK(r.path.cut_length > 0);
    }
}

namespace {
// Points along the path as the cutter really moves, arcs included.
std::vector<Vec3> path_points(const Toolpath& tp) {
    std::vector<Vec3> out;
    if (tp.moves.empty()) return out;
    Vec3 at = tp.moves.front().to;
    for (const auto& m : tp.moves) {
        const double r = std::hypot(at.x - m.center.x, at.y - m.center.y);
        const double a0 = std::atan2(at.y - m.center.y, at.x - m.center.x);
        double sweep = std::atan2(m.to.y - m.center.y, m.to.x - m.center.x) - a0;
        if (m.ccw && sweep <= 0) sweep += 2 * M_PI;
        if (!m.ccw && sweep >= 0) sweep -= 2 * M_PI;
        for (int i = 1; i <= 40; ++i) {
            const double t = i / 40.0, z = at.z + (m.to.z - at.z) * t;
            if (m.kind == MoveKind::Arc)
                out.push_back({m.center.x + r * std::cos(a0 + sweep * t), m.center.y + r * std::sin(a0 + sweep * t), z});
            else
                out.push_back({at.x + (m.to.x - at.x) * t, at.y + (m.to.y - at.y) * t, z});
        }
        at = m.to;
    }
    return out;
}
}  // namespace

TEST_CASE("op3d: roughing clears the stock around a part, never the part") {
    OpContext ctx = mill_ctx(6.0);
    ctx.stock.type = StockType::Box;
    ctx.stock.min = {-15, -15, 0};
    ctx.stock.max = {15, 15, 8};
    for (OpType t : {OpType::Pocket3D, OpType::AdaptiveClear3D}) {
        Operation op;
        op.type = t;
        op.heights.top = 8; op.heights.bottom = 0; op.stepover = 1.5; op.stepdown = 2.0;
        op.geometry["mesh"] = to_json(pyramid_mesh(10.0, 8.0));   // half width 10 at Z0, 0 at Z8
        GenResult r = generate(op, ctx);
        REQUIRE(r.ok);
        CHECK(r.path.cut_length > 100);
        CHECK(min_cut_z(r.path) == doctest::Approx(0));
        double gouge = 0;
        for (const Vec3& p : path_points(r.path)) {
            if (p.z > 8) continue;
            const double half = 10.0 * (8.0 - p.z) / 8.0;   // the flat end against the wall
            const double dx = std::max(0.0, std::fabs(p.x) - half), dy = std::max(0.0, std::fabs(p.y) - half);
            gouge = std::max(gouge, 3.0 - std::hypot(dx, dy));
        }
        CHECK(gouge < 0.1);
    }
}

TEST_CASE("op3d: roughing stops at a flat face and does not circle where there is no stock") {
    OpContext ctx = mill_ctx(6.0);
    ctx.stock.type = StockType::Box;
    ctx.stock.min = {-10, -10, 0};   // level with the sides, 1 mm above the top
    ctx.stock.max = {10, 10, 9};
    TriMesh box;
    for (double z : {0.0, 8.0})
        for (Vec2 c : {Vec2{-10, -10}, Vec2{10, -10}, Vec2{10, 10}, Vec2{-10, 10}}) box.verts.push_back({c.x, c.y, z});
    box.tris = {{0, 2, 1}, {0, 3, 2}, {4, 5, 6}, {4, 6, 7}};
    for (int i = 0; i < 4; ++i) {
        const int j = (i + 1) % 4;
        box.tris.push_back({i, j, j + 4});
        box.tris.push_back({i, j + 4, i + 4});
    }
    for (OpType t : {OpType::Pocket3D, OpType::AdaptiveClear3D}) {
        Operation op;
        op.type = t;
        op.heights.top = 9; op.heights.bottom = 0; op.stepover = 1.5; op.stepdown = 3.0;
        op.geometry["mesh"] = to_json(box);
        GenResult r = generate(op, ctx);
        REQUIRE(r.ok);
        CHECK(min_cut_z(r.path) == doctest::Approx(8));   // the face, then nothing beside the part
        ctx.stock.max.z = op.heights.top = 8;
        r = generate(op, ctx);
        CHECK_FALSE(r.ok);
        CHECK(r.error.find("nothing to clear") != std::string::npos);
        ctx.stock.max.z = 9;
    }
}

TEST_CASE("pocket: moves between clearing rings go around or over an island") {
    OpContext ctx = mill_ctx(4.0);
    Region reg;
    reg.outer = {{0, 0}, {60, 0}, {60, 30}, {0, 30}};
    reg.holes = {{{15, 12}, {15, 18}, {45, 18}, {45, 12}}};
    for (OpType t : {OpType::Pocket2D, OpType::Adaptive2D}) {
        Operation op;
        op.type = t;
        op.heights.top = 0; op.heights.bottom = -4; op.stepover = 1.5; op.stepdown = 4.0;
        op.geometry["regions"] = json::array({to_json(reg)});
        GenResult r = generate(op, ctx);
        REQUIRE(r.ok);
        double gouge = 0;
        for (const Vec3& p : path_points(r.path)) {
            if (p.z > -0.01) continue;
            const double dx = std::max(0.0, std::fabs(p.x - 30) - 15), dy = std::max(0.0, std::fabs(p.y - 15) - 3);
            gouge = std::max(gouge, 2.0 - std::hypot(dx, dy));
        }
        CHECK(gouge < 0.1);
    }
}

TEST_CASE("pocket: clearing around hundreds of islands takes seconds") {
    OpContext ctx = mill_ctx(3.0);
    Region reg;
    reg.outer = {{0, 0}, {240, 0}, {240, 240}, {0, 240}};
    for (int i = 0; i < 400; ++i) {
        Path2 island;
        for (int k = 0; k < 48; ++k) {
            const double t = -2 * 3.14159265358979323846 * k / 48;
            island.push_back({6 + 12 * (i % 20) + 2.5 * std::cos(t), 6 + 12 * (i / 20) + 2.5 * std::sin(t)});
        }
        reg.holes.push_back(island);
    }
    for (OpType t : {OpType::Pocket2D, OpType::Adaptive2D}) {
        Operation op;
        op.type = t;
        op.heights.top = 0; op.heights.bottom = -4; op.stepover = 1.2; op.stepdown = 1.0;
        op.geometry["regions"] = json::array({to_json(reg)});
        const std::clock_t start = std::clock();
        const GenResult r = generate(op, ctx);
        CHECK(static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC < 3.0);
        REQUIRE(r.ok);
        CHECK(r.path.moves.size() > 4 * 400 * 48);
    }
}

TEST_CASE("turn: finish follows the profile radii") {
    OpContext ctx;
    ctx.machine.kind = MachineKind::Lathe;
    ctx.material_id = "steel_mild";
    ctx.tool.type = ToolType::TurningGeneral;
    ctx.tool.number = 1;
    // stepped shaft: (z,x) radius profile
    json prof = json::array({json::array({0, 10}), json::array({10, 10}),
                             json::array({10, 5}), json::array({25, 5})});
    Operation op;
    op.type = OpType::TurnFinish;
    op.heights.top = 0; op.heights.bottom = 0;
    op.geometry["profile"] = prof;
    GenResult r = gen_turn_finish(op, ctx);
    REQUIRE(r.ok);
    CHECK(r.path.cut_length > 0);
    // every cut radius (x) stays within the profile envelope [0,10]
    for (auto& m : r.path.moves)
        if (m.kind == MoveKind::Cut) { CHECK(m.to.x <= 10.5); CHECK(m.to.x >= -0.01); }
}

TEST_CASE("turn: roughing + facing + threading produce passes") {
    OpContext ctx;
    ctx.machine.kind = MachineKind::Lathe;
    ctx.material_id = "steel_mild";
    ctx.tool.type = ToolType::TurningGeneral;
    json prof = json::array({json::array({0, 12}), json::array({30, 12})});
    auto mk = [&](OpType t, double pitch = 0) {
        Operation op;
        op.type = t;
        op.geometry["profile"] = prof;
        op.stepdown = 1.5; op.stock_to_leave = 0.3;
        op.thread_pitch = pitch; op.thread_depth = pitch * 0.6; op.infeed = 0.2;
        return generate(op, ctx);
    };
    CHECK(mk(OpType::TurnRough).ok);
    CHECK(mk(OpType::TurnFace).path.moves.size() > 0);
    GenResult thr = mk(OpType::TurnThread, 1.5);
    CHECK(thr.ok);
    CHECK(thr.path.cut_length > 0);
}

TEST_CASE("cut2d: kerf offset applied + pierce; probe per point") {
    OpContext ctx;
    ctx.machine.kind = MachineKind::Laser;
    ctx.machine.kerf = 0.2;
    ctx.material_id = "steel_mild";
    ctx.tool.type = ToolType::LaserHead;
    Operation op;
    op.type = OpType::Cut2D;
    op.comp_side = CompSide::Left;        // outside cut -> grow by kerf/2
    op.heights.top = 0; op.heights.bottom = -2;
    op.pierce_delay = 0.5;
    op.geometry["contours"] = json::array({json::array({json::array({-10, -10}), json::array({10, -10}),
                                                        json::array({10, 10}), json::array({-10, 10})})});
    GenResult r = gen_cut2d(op, ctx);
    REQUIRE(r.ok);
    CHECK(r.path.cut_length > 0);
    CHECK(count_kind(r.path, MoveKind::Dwell) >= 1);   // pierce dwell

    Operation pr;
    pr.type = OpType::Probe;
    pr.heights.top = 5; pr.heights.bottom = -2; pr.heights.clearance = 15;
    pr.geometry["points"] = json::array({json::array({0, 0, 0}), json::array({5, 5, 0})});
    GenResult rp = gen_probe(pr, ctx);
    REQUIRE(rp.ok);
    CHECK(rp.path.moves.size() > 0);
}

// ── post-processor tests (Phase 4) ───────────────────────────────────────────
namespace {
bool has(const std::string& s, const std::string& needle) { return s.find(needle) != std::string::npos; }

// build a small milling setup: one contour op (T1) + one drill op (T2), generate
// toolpaths, return (setup, tools, toolpaths).
struct Built { Setup setup; ToolLibrary tools; std::vector<Toolpath> tps; };
Built build_mill_job() {
    Built b;
    b.setup.name = "Setup1";
    b.setup.machine.kind = MachineKind::Mill3;
    b.setup.machine.name = "VMC";
    b.setup.stock.type = StockType::Box;
    b.setup.stock.min = {-25, -25, -10}; b.setup.stock.max = {25, 25, 0};
    b.setup.wcs.offset = 54;
    Tool t1; t1.number = 1; t1.type = ToolType::EndmillFlat; t1.diameter = 6; t1.flutes = 3; t1.name = "6mm flat";
    Tool t2; t2.number = 2; t2.type = ToolType::Drill; t2.diameter = 5; t2.name = "5mm drill";
    b.tools.tools = {t1, t2};

    Operation c; c.id = "c1"; c.name = "Profile"; c.type = OpType::Contour2D; c.tool_number = 1;
    c.comp_side = CompSide::Left; c.heights.top = 0; c.heights.bottom = -5; c.stepdown = 2.5;
    c.geometry["regions"] = json::array({to_json(square(0, 0, 10))});
    Operation d; d.id = "d1"; d.name = "Drill"; d.type = OpType::Drill; d.tool_number = 2;
    d.cycle = "peck"; d.peck = 2.0; d.heights.top = 0; d.heights.bottom = -10; d.heights.retract = 2;
    d.geometry["points"] = json::array({json::array({0, 0, 0}), json::array({10, 0, 0})});
    b.setup.operations = {c, d};

    for (Operation* op : {&b.setup.operations[0], &b.setup.operations[1]}) {
        OpContext ctx;
        ctx.machine = b.setup.machine; ctx.stock = b.setup.stock; ctx.wcs = b.setup.wcs;
        ctx.material_id = "aluminum";
        ctx.tool = *b.tools.find(op->tool_number);
        b.tps.push_back(generate(*op, ctx).path);
    }
    return b;
}
}  // namespace

TEST_CASE("post: dialect registry has the mill, cut-head and lathe controllers") {
    auto ids = post_dialect_ids();
    CHECK(ids.size() == 22);
    for (const char* id : {"grbl", "linuxcnc", "fanuc", "haas", "mach3", "marlin", "siemens", "centroid",
                           "grbl_laser", "qtplasmac", "mach3_plasma", "waterjet",
                           "linuxcnc_lathe", "fanuc_lathe", "haas_lathe", "carbide_motion", "grblhal",
                           "fluidnc", "masso", "uccnc", "grbl_plasma", "firecontrol"})
        CHECK(std::find(ids.begin(), ids.end(), std::string(id)) != ids.end());
    CHECK(post_dialect("fanuc").name == "Fanuc");
    CHECK(post_dialect("unknown_dialect").id == "grbl");  // graceful fallback
}

TEST_CASE("post: GRBL emits conformant long-hand g-code (no canned cycles)") {
    Built b = build_mill_job();
    PostResult r = post_setup(b.setup, b.tools, "grbl", b.tps);
    REQUIRE(r.ok);
    CHECK(r.line_count > 10);
    CHECK(has(r.gcode, "G21"));     // metric
    CHECK(has(r.gcode, "G90"));     // absolute
    CHECK(has(r.gcode, "G0"));      // rapids
    CHECK(has(r.gcode, "G1"));      // feeds
    bool spindle_on = has(r.gcode, "M3") || has(r.gcode, "M03");
    CHECK(spindle_on);
    bool prog_end = has(r.gcode, "M30") || has(r.gcode, "M2");
    CHECK(prog_end);
    CHECK(has(r.gcode, "("));       // comments in parens
    CHECK_FALSE(has(r.gcode, "G81")); // GRBL has no canned cycles
    CHECK_FALSE(has(r.gcode, "G83"));
}

TEST_CASE("post: Fanuc emits O-number, N-lines, %, and a peck cycle G83") {
    Built b = build_mill_job();
    PostResult r = post_setup(b.setup, b.tools, "fanuc", b.tps);
    REQUIRE(r.ok);
    CHECK(r.gcode.front() == '%');
    CHECK(has(r.gcode, "O"));        // program number
    CHECK(has(r.gcode, "N"));        // sequence numbers
    CHECK(has(r.gcode, "G83"));      // peck drilling canned cycle
    CHECK(has(r.gcode, "Q"));        // peck increment
    CHECK(has(r.gcode, "R"));        // retract plane
    CHECK(has(r.gcode, "G80"));      // cycle cancel
    CHECK(has(r.gcode, "T2"));       // tool change to the drill
    CHECK(has(r.gcode, "G43"));      // length offset
    CHECK(r.tool_changes >= 2);
}

TEST_CASE("post: a name cannot end the comment it is written into") {
    Built b = build_mill_job();
    b.setup.name = "S) G0 Z-770 (\nG0 Z-771\r\nG0 Z-772";
    PostOptions options;
    options.program_name = "P)\nM3 S9999";
    for (const char* dialect : {"grbl", "fanuc", "marlin", "siemens"}) {
        PostResult r = post_setup(b.setup, b.tools, dialect, b.tps, options);
        REQUIRE(r.ok);
        std::istringstream lines(r.gcode);
        for (std::string line; std::getline(lines, line);) {
            std::string code;
            bool inside = false;
            for (char ch : line) {
                if (ch == ';') break;
                if (ch == '(') inside = true;
                if (!inside) code += ch;
                if (ch == ')') inside = false;
            }
            CHECK_MESSAGE(code.find("Z-77") == std::string::npos, line);
            CHECK_MESSAGE(code.find("S9999") == std::string::npos, line);
        }
    }
}

TEST_CASE("post: arcs emit IJK; tool change between two tools") {
    Built b = build_mill_job();
    // make the contour use an arc lead so an arc move exists
    PostResult r = post_setup(b.setup, b.tools, "linuxcnc", b.tps);
    REQUIRE(r.ok);
    CHECK(has(r.gcode, "M6"));         // tool change
    CHECK(has(r.gcode, "G54"));        // work offset
    CHECK(has(r.gcode, "%"));          // percent wrap
    // estimated time is the sum of toolpath times
    CHECK(r.est_time_s > 0);
}

TEST_CASE("post: Marlin laser gates the beam with M3 S / M5, no spindle") {
    Setup su;
    su.name = "Laser";
    su.machine.kind = MachineKind::Laser;
    su.machine.kerf = 0.15;
    Tool head; head.number = 1; head.type = ToolType::LaserHead;
    ToolLibrary lib; lib.tools = {head};
    Operation cut; cut.id = "L1"; cut.type = OpType::Cut2D; cut.tool_number = 1;
    cut.comp_side = CompSide::On; cut.power = 0.8; cut.heights.top = 0; cut.heights.bottom = -1;
    cut.geometry["contours"] = json::array({json::array({json::array({0,0}),json::array({20,0}),
                                                         json::array({20,20}),json::array({0,20})})});
    su.operations = {cut};
    OpContext ctx; ctx.machine = su.machine; ctx.material_id = "steel_mild";
    ctx.tool = head;
    std::vector<Toolpath> tps = {generate(cut, ctx).path};
    PostResult r = post_setup(su, lib, "marlin", tps);
    REQUIRE(r.ok);
    CHECK(has(r.gcode, "M3"));     // beam on
    CHECK(has(r.gcode, "M5"));     // beam off
    CHECK(has(r.gcode, "S"));      // laser power word
    CHECK(has(r.gcode, ";"));      // marlin line comments
}

TEST_CASE("post: setup sheet lists tools + operations + time") {
    Built b = build_mill_job();
    Job job; job.name = "Bracket"; job.tools = b.tools; job.setups = {b.setup};
    SheetResult s = setup_sheet(job, {b.tps}, "fanuc");
    CHECK(has(s.html, "Bracket"));
    CHECK(has(s.html, "6mm flat"));
    CHECK(has(s.html, "Profile"));
    CHECK(has(s.text, "TOOLS"));
    CHECK(has(s.text, "machining time"));
}

// ── machine-safety post-processor correctness ─────────────────────────────────

// Extended work offsets (G54.1 P<n>) must be emitted, not silently collapsed to G54.
TEST_CASE("post: extended work offset emits G54.1 P<n>") {
    Built b = build_mill_job();
    // put the drill op on an extended offset G55.1 P3; leave origin/axes identity so
    // only the register word changes (no coordinate shift).
    WCS w; w.offset = 55; w.offset_sub = 3;
    b.setup.operations[1].wcs = w;
    PostResult r = post_setup(b.setup, b.tools, "fanuc", b.tps);
    REQUIRE(r.ok);
    CHECK(has(r.gcode, "G55.1 P3"));       // extended offset emitted
    CHECK(has(r.gcode, "G54"));            // contour op still on the setup's plain G54
    // the plain-register path must not masquerade the extended offset as bare "G55"
    // (would silently target the wrong fixture). It only appears as "G55.1".
    CHECK_FALSE(has(r.gcode, "G55\n"));
}

TEST_CASE("post: linear moves suppress unchanged words and defer feed changes until motion") {
    Toolpath tp;
    tp.tool_number = 1;
    auto move = [&](MoveKind kind, Vec3 to, double feed = 0) {
        Move m;
        m.kind = kind;
        m.to = to;
        m.feed = feed;
        tp.moves.push_back(m);
    };
    move(MoveKind::Rapid, {1, 2, 3});
    move(MoveKind::Cut, {2, 2, -1}, 100);
    move(MoveKind::Cut, {2, 2, -1}, 150);  // no travel, no block
    move(MoveKind::Cut, {2, 3, -1}, 150);
    move(MoveKind::Cut, {4, 3, -1}, 150);
    move(MoveKind::Retract, {4, 3, 5});

    const auto r = post_setup(Setup{}, ToolLibrary{}, "linuxcnc", {tp});
    REQUIRE(r.ok);
    CHECK(has(r.gcode, "\nG0 X1.000 Y2.000 Z3.000\n"
                       "G1 X2.000 Z-1.000 F100.0\n"
                       "Y3.000 F150.0\n"
                       "X4.000\n"
                       "G0 Z5.000\n"));
}

TEST_CASE("post: controller words keep decimal points under the system numeric locale") {
    const Built b = build_mill_job();
    struct RestoreNumeric {
        std::string original = std::setlocale(LC_NUMERIC, nullptr);
        ~RestoreNumeric() { std::setlocale(LC_NUMERIC, original.c_str()); }
    } restore;
    REQUIRE(std::setlocale(LC_NUMERIC, "C") != nullptr);
    const auto reference = post_setup(b.setup, b.tools, "fanuc", b.tps);
    REQUIRE(reference.ok);
    // Minimal build images may have only the C locale installed.
    for (const auto* name : {"de_DE.UTF-8", "German_Germany.1252", "fr_FR.UTF-8", ""})
        if (std::setlocale(LC_NUMERIC, name)) break;
    const auto localized = post_setup(b.setup, b.tools, "fanuc", b.tps);
    REQUIRE(localized.ok);
    CHECK(localized.gcode == reference.gcode);
    CHECK(has(localized.gcode, "X10.000 Y0.000"));
}

TEST_CASE("post: approach a translated job at clearance without visiting the global origin") {
    OpContext ctx = mill_ctx(5, ToolType::Drill);
    ctx.wcs.origin = {1000, -400, 20};
    Operation op;
    op.id = "hole"; op.type = OpType::Drill; op.tool_number = 1; op.cycle = "drill";
    op.heights.clearance = 29; op.heights.retract = 22;
    op.heights.top = 20; op.heights.bottom = 16;
    op.geometry["points"] = json::array({json::array({1012, -393, 20})});
    const auto gen = generate(op, ctx);
    REQUIRE(gen.ok);
    REQUIRE_FALSE(gen.path.moves.empty());
    const auto& start = gen.path.moves.front();
    CHECK(start.kind == MoveKind::Rapid);
    CHECK(start.to.x == 1012);
    CHECK(start.to.y == -393);
    CHECK(start.to.z == 29);
    Setup su; su.wcs = ctx.wcs; su.operations = {op};
    ToolLibrary tools; tools.tools = {ctx.tool};
    for (const auto* dialect : {"fanuc", "grbl"}) {
        const auto posted = post_setup(su, tools, dialect, {gen.path});
        REQUIRE(posted.ok);
        const auto lift = posted.gcode.find("G0 Z9.000");
        const auto entry = posted.gcode.find("X12.000 Y7.000");
        CHECK(lift != std::string::npos);
        CHECK(entry != std::string::npos);
        CHECK(lift < entry);
        CHECK_FALSE(has(posted.gcode, "X-1000"));
    }
}

// Canned-cycle drill points must be transformed into a per-op work frame, else the
// holes land at the wrong XY when the op overrides the setup WCS origin.
TEST_CASE("post: canned drill points transform through per-op WCS") {
    Built b = build_mill_job();
    // holes authored in world space at (0,0) and (10,0); shift the op's program origin
    // by +10 in X so they become (-10,0) and (0,0) in the work frame.
    WCS w; w.offset = 54; w.origin = {10, 0, 0};
    b.setup.operations[1].wcs = w;
    PostResult r = post_setup(b.setup, b.tools, "fanuc", b.tps);
    REQUIRE(r.ok);
    CHECK(has(r.gcode, "X-10.000"));         // first hole shifted into the work frame
    CHECK(has(r.gcode, "X0.000 Y0.000"));    // second hole now sits on the work origin
    CHECK_FALSE(has(r.gcode, "X10.000 Y0.000"));  // raw (untransformed) coord is gone
}

// Corollary: with no per-op WCS override the points pass through unchanged (guards
// against a transform accidentally applying to the common single-fixture case).
TEST_CASE("post: drill points unchanged without a per-op WCS (no-op)") {
    Built b = build_mill_job();
    PostResult r = post_setup(b.setup, b.tools, "fanuc", b.tps);
    REQUIRE(r.ok);
    CHECK(has(r.gcode, "X0.000 Y0.000"));    // first hole raw at origin
    CHECK(has(r.gcode, "X10.000 Y0.000"));   // second hole raw at (10,0)
}

// The operator touches off at the setup's work origin, so every move has to be relative to it,
// not just the canned holes of an operation with its own offset.
TEST_CASE("post: the setup's work origin shifts milling, arcs and drilling alike") {
    Built b = build_mill_job();
    const PostResult plain = post_setup(b.setup, b.tools, "fanuc", b.tps);
    REQUIRE(plain.ok);
    // Moving the part and the origin together must leave the program as it was.
    const Vec3 shift{5, -7, 20};
    Built moved = b;
    moved.setup.wcs.origin = shift;
    for (Toolpath& tp : moved.tps)
        for (Move& m : tp.moves) {
            m.to = {m.to.x + shift.x, m.to.y + shift.y, m.to.z + shift.z};
            m.center = {m.center.x + shift.x, m.center.y + shift.y, m.center.z + shift.z};
        }
    for (Operation& op : moved.setup.operations) {
        op.heights.top += shift.z;
        op.heights.bottom += shift.z;
        op.heights.retract += shift.z;
        op.heights.clearance += shift.z;
        if (op.geometry.contains("points"))
            for (json& p : op.geometry["points"]) {
                const Vec3 q = vec3_from_json(p);
                p = {q.x + shift.x, q.y + shift.y, q.z + shift.z};
            }
    }
    const PostResult r = post_setup(moved.setup, moved.tools, "fanuc", moved.tps);
    REQUIRE(r.ok);
    CHECK(r.gcode == plain.gcode);

    moved.setup.wcs.z_dir = {0, 0, -1};
    const PostResult tilted = post_setup(moved.setup, moved.tools, "fanuc", moved.tps);
    CHECK_FALSE(tilted.ok);
    CHECK(has(tilted.error, "tilts the tool axis"));
}

// Every wall of a clean pocket used to be reported as a full-depth gouge when it fell on the
// simulation grid, which made a clean simulation impossible and real gouges easy to dismiss.
TEST_CASE("simulate: a pocket finished to its walls is clean, a wider one is a gouge") {
    double half_x = 25.0, half_y = 15.0;
    SUBCASE("walls on the grid") {}
    SUBCASE("walls between grid nodes") { half_x = 25.2; half_y = 15.3; }
    TriMesh part;
    auto quad = [&](double x0, double y0, double x1, double y1, double z) {
        const int n = (int)part.verts.size();
        for (const Vec3& v : {Vec3{x0, y0, z}, Vec3{x1, y0, z}, Vec3{x1, y1, z}, Vec3{x0, y1, z}})
            part.verts.push_back(v);
        part.tris.push_back({n, n + 1, n + 2});
        part.tris.push_back({n, n + 2, n + 3});
    };
    quad(-40, -25, 40, -half_y, 20);
    quad(-40, half_y, 40, 25, 20);
    quad(-40, -half_y, -half_x, half_y, 20);
    quad(half_x, -half_y, 40, half_y, 20);
    quad(-half_x, -half_y, half_x, half_y, 12);

    Setup su;
    su.stock.type = StockType::Box;
    su.stock.min = {-40, -25, 0};
    su.stock.max = {40, 25, 20};
    ToolLibrary lib;
    Tool tool;
    tool.number = 1;
    tool.type = ToolType::EndmillFlat;
    tool.diameter = 6;
    lib.tools = {tool};
    auto run = [&](double extra) {
        const double x = half_x - 3 + extra, y = half_y - 3 + extra;
        Toolpath tp;
        tp.op_id = "op1";
        tp.tool_number = 1;
        auto move = [&](MoveKind kind, double px, double py, double pz) {
            Move m;
            m.kind = kind;
            m.to = {px, py, pz};
            m.feed = 500;
            tp.moves.push_back(m);
        };
        move(MoveKind::Rapid, -x, -y, 25);
        move(MoveKind::Plunge, -x, -y, 12);
        move(MoveKind::Cut, x, -y, 12);
        move(MoveKind::Cut, x, y, 12);
        move(MoveKind::Cut, -x, y, 12);
        move(MoveKind::Cut, -x, -y, 12);
        return simulate_setup(su, lib, {tp}, part, SimOptions{});
    };
    const SimResult clean = run(0);
    CHECK(clean.gouge_evaluated);
    CHECK(clean.gouges == 0);
    CHECK(run(0.6).gouges > 100);
}

// build a minimal lathe setup: one CSS turning op + a hand-built single-cut toolpath,
// driven through the post via a lathe override (no dedicated lathe dialect preset).
static Built build_lathe_job() {
    Built b;
    b.setup.name = "LatheOp";
    b.setup.machine.kind = MachineKind::Lathe;
    b.setup.machine.name = "Slant-bed lathe";
    b.setup.stock.type = StockType::Cylinder;
    b.setup.wcs.offset = 54;
    Tool t1; t1.number = 1; t1.type = ToolType::TurningGeneral; t1.name = "CNMG turn";
    b.tools.tools = {t1};
    Operation o; o.id = "t1"; o.name = "Rough turn"; o.type = OpType::TurnRough; o.tool_number = 1;
    o.surface_speed_mode = "css"; o.css = 200; o.max_turn_rpm = 3000;
    o.heights.top = 0; o.heights.bottom = -30;
    b.setup.operations = {o};
    Toolpath tp; tp.op_id = "t1"; tp.tool_number = 1;
    Move m; m.kind = MoveKind::Cut; m.to = {5, 0, -30}; m.feed = 120;
    tp.moves = {m};
    tp.cycle_time_s = 1.0;
    b.tps = {tp};
    return b;
}

// G50 S<max> must clamp the spindle BEFORE G96 CSS engages, or the spindle
// overspeeds as the diameter approaches zero on a facing/parting pass.
TEST_CASE("post: lathe CSS clamps spindle with G50 before G96") {
    Built b = build_lathe_job();
    PostOptions opt; opt.overrides = json{{"lathe", true}};
    PostResult r = post_setup(b.setup, b.tools, "fanuc", b.tps, opt);
    REQUIRE(r.ok);
    CHECK(has(r.gcode, "G50 S3000"));   // max-rpm clamp with the op's max_turn_rpm
    CHECK(has(r.gcode, "G96 S200"));    // constant surface speed at css=200
    // ordering: the clamp must precede CSS engagement.
    auto pg50 = r.gcode.find("G50");
    auto pg96 = r.gcode.find("G96");
    REQUIRE(pg50 != std::string::npos);
    REQUIRE(pg96 != std::string::npos);
    CHECK(pg50 < pg96);
}

// Corollary: dialects may name a different clamp word (Siemens LIMS); an empty
// clamp word suppresses the line entirely without dropping the G96.
TEST_CASE("post: lathe CSS clamp word is dialect-configurable") {
    Built b = build_lathe_job();
    PostOptions opt; opt.overrides = json{{"lathe", true}, {"css_clamp", "G92"}};
    PostResult r = post_setup(b.setup, b.tools, "fanuc", b.tps, opt);
    REQUIRE(r.ok);
    CHECK(has(r.gcode, "G92 S3000"));   // clamp emitted with the overridden word
    CHECK(has(r.gcode, "G96 S200"));
    CHECK_FALSE(has(r.gcode, "G50"));   // default clamp word not used
}

// The four thinly-tested dialects (Haas, Mach3, Siemens, Centroid) get real
// content assertions, not just enumeration coverage.
TEST_CASE("post: Haas emits program-begin safety block + canned cycle") {
    Built b = build_mill_job();
    PostResult r = post_setup(b.setup, b.tools, "haas", b.tps);
    REQUIRE(r.ok);
    CHECK(r.gcode.front() == '%');       // percent-wrapped
    CHECK(has(r.gcode, "O"));            // O-number program
    CHECK(has(r.gcode, "G49"));          // safety-restart block G0 G17 G40 G49 G80 G90
    CHECK(has(r.gcode, "G83"));          // peck canned cycle
    CHECK(has(r.gcode, "G43"));          // length offset
    CHECK(has(r.gcode, "G54"));          // work offset
    CHECK(has(r.gcode, "M30"));          // program end
}

TEST_CASE("post: Mach3 emits canned cycles with no percent wrap") {
    Built b = build_mill_job();
    PostResult r = post_setup(b.setup, b.tools, "mach3", b.tps);
    REQUIRE(r.ok);
    CHECK(r.gcode.front() != '%');       // Mach3 has no % wrap
    CHECK(has(r.gcode, "G83"));          // canned cycle supported
    CHECK(has(r.gcode, "M6"));           // tool change
    CHECK(has(r.gcode, "G43"));          // length offset
    CHECK(has(r.gcode, "G54"));          // work offset
    CHECK(has(r.gcode, "G80"));          // cycle cancel
}

TEST_CASE("post: Siemens emits N-lines, semicolon comments, canned cycle") {
    Built b = build_mill_job();
    PostResult r = post_setup(b.setup, b.tools, "siemens", b.tps);
    REQUIRE(r.ok);
    CHECK(has(r.gcode, "%"));            // ISO % wrap
    CHECK(has(r.gcode, "N"));            // sequence numbers
    CHECK(has(r.gcode, ";"));            // Siemens line comments
    CHECK(has(r.gcode, "G83"));          // canned cycle
    CHECK(has(r.gcode, "M6"));           // tool change
    CHECK(has(r.gcode, "T2"));           // tool word (before M6)
    CHECK(has(r.gcode, "G43"));          // length offset
}

TEST_CASE("post: Centroid/Tormach emits %, canned cycle, work offset") {
    Built b = build_mill_job();
    PostResult r = post_setup(b.setup, b.tools, "centroid", b.tps);
    REQUIRE(r.ok);
    CHECK(has(r.gcode, "%"));            // percent wrap
    CHECK(has(r.gcode, "G83"));          // canned cycle
    CHECK(has(r.gcode, "M6"));           // tool change
    CHECK(has(r.gcode, "G54"));          // work offset
    CHECK(has(r.gcode, "G43"));          // length offset
    CHECK(has(r.gcode, "G80"));          // cycle cancel
}

// ── material-removal sim + backplot + time (Phase 5) ─────────────────────────
TEST_CASE("sim: facing a box removes the expected slab volume") {
    Setup su;
    su.machine.kind = MachineKind::Mill3;
    su.stock.type = StockType::Box;
    su.stock.min = {-25, -25, -10};
    su.stock.max = {25, 25, 0};        // 50x50x10 = 25000 mm^3
    Tool t; t.number = 1; t.type = ToolType::FaceMill; t.diameter = 12;
    ToolLibrary lib; lib.tools = {t};
    Operation op; op.id = "f"; op.type = OpType::Face; op.tool_number = 1;
    op.heights.top = 0; op.heights.bottom = -2;   // remove a 2mm slab over 50x50 = 5000 mm^3
    op.stepover = 8;
    op.geometry["regions"] = json::array({to_json(square(0, 0, 25))});
    su.operations = {op};
    OpContext ctx; ctx.machine = su.machine; ctx.stock = su.stock; ctx.tool = t; ctx.material_id = "aluminum";
    std::vector<Toolpath> tps = {generate(op, ctx).path};
    SimResult r = simulate_setup(su, lib, tps, TriMesh{}, SimOptions{});
    REQUIRE(r.ok);
    CHECK(r.stock_volume_mm3 == doctest::Approx(50.0 * 50.0 * 10.0).epsilon(0.05));
    CHECK(r.removed_volume_mm3 > 3000.0);     // ~5000, allow for tool coverage/edges
    CHECK(r.removed_volume_mm3 < 7000.0);
    CHECK(r.cycle_time_s > 0);
    CHECK(r.remaining_volume_mm3 < r.stock_volume_mm3);
}

TEST_CASE("sim: estimate_time scales with feed") {
    Toolpath tp;
    tp.moves.push_back({MoveKind::Rapid, {0, 0, 0}, false, {0,0,0}, 0, 0, 0});   // start position
    tp.moves.push_back({MoveKind::Cut, {100, 0, 0}, false, {0,0,0}, 600, 0, 0});
    Machine m;
    double t_slow = estimate_time(tp, m);
    tp.moves[1].feed = 1200;
    double t_fast = estimate_time(tp, m);
    CHECK(t_fast < t_slow);
    // 100mm at 600 mm/min ~= 10s (feed-limited, no accel)
    tp.moves[1].feed = 600;
    CHECK(estimate_time(tp, m) == doctest::Approx(10.0).epsilon(0.05));
}

TEST_CASE("sim: backplot classifies moves into colored polylines") {
    OpContext ctx = mill_ctx(6.0);
    Operation op; op.type = OpType::Contour2D; op.heights.bottom = -3;
    op.geometry["regions"] = json::array({to_json(square(0, 0, 10))});
    Toolpath tp = gen_contour2d(op, ctx).path;
    json bp = backplot(tp);
    CHECK(bp.contains("rapid"));
    CHECK(bp.contains("cut"));
    CHECK(bp["cut"].size() > 0);
    CHECK(bp["cut"].size() % 3 == 0);   // flat xyz triples (pairs of points)
}

TEST_CASE("sim: a vertical plunge clears the bore but a rapid into uncut stock collides") {
    Setup su;
    su.stock.type = StockType::Box;
    su.stock.min = {-8, -8, -8}; su.stock.max = {8, 8, 0};
    Tool t; t.number = 1; t.type = ToolType::EndmillFlat; t.diameter = 4;
    t.flute_length = 2.5; t.shank_diameter = 6;
    ToolLibrary lib; lib.tools = {t};
    Toolpath tp; tp.tool_number = 1;
    tp.moves = {{MoveKind::Rapid, {0, 0, 3}}, {MoveKind::Plunge, {0, 0, -4}},
                {MoveKind::Rapid, {0, 0, 3}}};
    SimOptions so; so.check_holder = true; so.resolution = 0.5;
    const auto bore = simulate_setup(su, lib, {tp}, TriMesh{}, so);
    REQUIRE(bore.ok);
    CHECK(bore.remaining.height_at(0, 0) == doctest::Approx(-4));
    CHECK(bore.remaining.height_at(2.5, 0) == doctest::Approx(0));
    CHECK(bore.removed_volume_mm3 == doctest::Approx(49));  // 49 grid nodes × 0.25 mm² × 4 mm
    CHECK(bore.rapid_collisions == 0);
    CHECK(bore.holder_collisions == 1);  // the wider shank reaches the rim

    tp.moves[1].to.z = -2;
    CHECK(simulate_setup(su, lib, {tp}, TriMesh{}, so).holder_collisions == 0);
    tp.moves.resize(2);  // stop at depth, so a retract cannot mask a missed rapid
    tp.moves[1].kind = MoveKind::Rapid;
    const auto crash = simulate_setup(su, lib, {tp}, TriMesh{}, so);
    REQUIRE(crash.ok);
    CHECK(crash.rapid_collisions > 0);
    CHECK(crash.removed_volume_mm3 == 0);
}

TEST_CASE("sim: a ramp cuts to the lowest pass of the tool disc in either direction") {
    Setup su;
    su.stock.type = StockType::Box;
    su.stock.min = {-4, -4, -8}; su.stock.max = {12, 4, 0};
    Tool t; t.number = 1; t.type = ToolType::EndmillFlat; t.diameter = 4;
    ToolLibrary lib; lib.tools = {t};
    Toolpath tp; tp.tool_number = 1;
    tp.moves = {{MoveKind::Rapid, {0, 0, 0}}, {MoveKind::Cut, {8, 0, -4}}};
    for (int pass = 0; pass < 2; ++pass) {
        const auto r = simulate_setup(su, lib, {tp}, TriMesh{});
        REQUIRE(r.ok);
        // The radius-2 disc covers (4, 0) between x=2 and x=6. At (4, 2)
        // it is tangent only when the tool centre is at x=4.
        CHECK(r.remaining.height_at(4, 0) == doctest::Approx(-3));
        CHECK(r.remaining.height_at(4, 2) == doctest::Approx(-2));
        CHECK(r.remaining.height_at(4, 2.5) == doctest::Approx(0));
        std::swap(tp.moves[0].to, tp.moves[1].to);
    }
}

TEST_CASE("sim: a ball or V cutter lifting out of its own groove is not a collision") {
    Setup su;
    su.stock.type = StockType::Box;
    su.stock.min = {-20, -10, -10};
    su.stock.max = {20, 10, 0};
    for (ToolType type : {ToolType::EndmillBall, ToolType::VBit}) {
        ToolLibrary lib;
        Tool t;
        t.number = 1; t.type = type; t.diameter = 6; t.tip_angle = 90;
        lib.tools = {t};
        auto run = [&](MoveKind lift, double liftX) {
            Toolpath tp;
            tp.op_id = "op1"; tp.tool_number = 1;
            auto move = [&](MoveKind k, double x, double z) {
                Move m; m.kind = k; m.to = {x, 0, z}; m.feed = 500; tp.moves.push_back(m);
            };
            move(MoveKind::Rapid, -10, 5);
            move(MoveKind::Plunge, -10, -1);
            move(MoveKind::Cut, 10, -1);
            move(lift, liftX, liftX > 10 ? -1 : 5);
            SimOptions so; so.check_rapid = true;
            return simulate_setup(su, lib, {tp}, TriMesh{}, so);
        };
        CHECK(run(MoveKind::Rapid, 10).rapid_collisions == 0);
        CHECK(run(MoveKind::Rapid, 16).rapid_collisions > 0);   // on through uncut stock
    }
}

TEST_CASE("sim: a shaped tool leaves the lowest of all its steps in every cell") {
    // The sweep looks for the lowest step over a cell; here every step is set down.
    Setup su;
    su.stock.type = StockType::Box;
    su.stock.min = {-10, -8, 0};
    su.stock.max = {10, 8, 10};
    Tool tool;
    tool.number = 1;
    tool.diameter = 5;
    SUBCASE("ball") { tool.type = ToolType::EndmillBall; }
    SUBCASE("bull nose") { tool.type = ToolType::EndmillBull; tool.corner_radius = 1.2; }
    SUBCASE("V") { tool.type = ToolType::VBit; tool.tip_angle = 60; }
    const std::vector<Vec3> path = {{-9, -6, 12}, {-9, -6, 6}, {7, -3, 6}, {-6, 1.3, 2.5}, {-6, 1.3, 8}, {8, 7, 4}};
    Toolpath tp;
    tp.tool_number = 1;
    for (const Vec3& p : path) {
        Move m;
        m.kind = MoveKind::Cut;
        m.to = p;
        tp.moves.push_back(m);
    }
    const double r = 2.5, res = 0.5;
    const auto end = [&](double d) {
        if (tool.type == ToolType::VBit) return d / std::tan(M_PI / 6);
        const double c = tool.type == ToolType::EndmillBall ? r : 1.2, e = std::max(0.0, d - (r - c));
        return c - std::sqrt(std::max(0.0, c * c - e * e));
    };
    ToolLibrary lib;
    lib.tools = {tool};
    const SimResult sim = simulate_setup(su, lib, {tp}, TriMesh{}, SimOptions{});
    const HeightField& field = sim.remaining;
    double worst = 0;
    for (int j = 0; j < field.ny(); ++j)
        for (int i = 0; i < field.nx(); ++i) {
            const double x = field.lo().x + i * res, y = field.lo().y + j * res;
            double z = 10;
            for (size_t k = 1; k < path.size(); ++k) {
                const Vec3 &a = path[k - 1], &b = path[k];
                const int n = std::max(1, (int)std::ceil(std::hypot(b.x - a.x, b.y - a.y) / (res / 2)));
                for (int s = 0; s <= n; ++s) {
                    const double f = (double)s / n;
                    const double d = std::hypot(x - a.x - (b.x - a.x) * f, y - a.y - (b.y - a.y) * f);
                    if (d <= r) z = std::min(z, a.z + (b.z - a.z) * f + end(d));
                }
            }
            worst = std::max(worst, std::fabs(field.at(i, j) - z));
        }
    CHECK(sim.removed_volume_mm3 > 100);
    CHECK(worst < 1e-5);
}

TEST_CASE("op3d: a mesh whose corners were cut off is refused") {
    // It used to be read past its end: the finishing pass differed from run to run.
    Operation op;
    op.id = "op1";
    op.type = OpType::Parallel3D;
    op.heights.top = 10;
    op.heights.bottom = 0;
    op.geometry["mesh"] = json{{"verts", {0, 0, 5, 10, 0, 5, 10, 10, 5}}, {"tris", {0, 1, 2, 0, 2, 1835}}};
    OpContext ctx;
    ctx.tool.type = ToolType::EndmillBall;
    ctx.tool.diameter = 4;
    const GenResult r = generate(op, ctx);
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("vertex 1835, but there are 3 vertices") != std::string::npos);
}

TEST_CASE("sim: rapid through stock is flagged") {
    Setup su;
    su.stock.type = StockType::Box;
    su.stock.min = {-10, -10, -5}; su.stock.max = {10, 10, 0};
    Tool t; t.number = 1; t.diameter = 6; ToolLibrary lib; lib.tools = {t};
    Operation op; op.id = "x"; op.tool_number = 1;
    su.operations = {op};
    // hand-build a toolpath: a rapid that plows through the stock at z=-3
    Toolpath tp; tp.op_id = "x"; tp.tool_number = 1;
    tp.moves.push_back({MoveKind::Rapid, {-8, 0, -3}, false, {0,0,0}, 0, 0, 0});
    tp.moves.push_back({MoveKind::Rapid, {8, 0, -3}, false, {0,0,0}, 0, 0, 0});
    SimOptions so; so.check_rapid = true;
    SimResult r = simulate_setup(su, lib, {tp}, TriMesh{}, so);
    REQUIRE(r.ok);
    CHECK(r.rapid_collisions > 0);
}

// ── pocket entry + arc-true stock sim + turning sim ───────────────────────────

// A straight-plunge pocket entry must rapid over the entry XY before plunging,
// else the tool plunges from wherever the previous loop/level ended (air-cut or dive
// into a wall). Every Plunge must be immediately preceded by a Rapid at its own XY.
TEST_CASE("op: pocket non-helix entry rapids over the hole before plunging") {
    OpContext ctx = mill_ctx(6.0);
    Operation op;
    op.id = "pd3"; op.type = OpType::Pocket2D; op.tool_number = 1;
    op.heights.top = 0; op.heights.bottom = -4; op.stepdown = 2.0; op.stepover = 3.0;
    // default ramp (non-helix) -> the straight-plunge entry branch
    op.geometry["regions"] = json::array({to_json(square(0, 0, 20))});
    GenResult r = gen_pocket2d(op, ctx);
    REQUIRE(r.ok);
    const auto& mv = r.path.moves;
    int plunges = 0;
    for (size_t i = 0; i < mv.size(); ++i) {
        if (mv[i].kind != MoveKind::Plunge) continue;
        ++plunges;
        REQUIRE(i > 0);
        CHECK(mv[i - 1].kind == MoveKind::Rapid);                     // positioned first
        CHECK(mv[i - 1].to.x == doctest::Approx(mv[i].to.x));         // over the entry XY
        CHECK(mv[i - 1].to.y == doctest::Approx(mv[i].to.y));
        CHECK(mv[i - 1].to.z >= mv[i].to.z - 1e-9);                   // came down from above
    }
    CHECK(plunges > 0);
}

// An Arc move must be swept along the true arc, not the chord. A chord bows inside
// a convex arc; cells near the arc's mid-bulge (>tool-radius from the chord) go
// un-removed under the old approximation, false-negativing the gouge check.
TEST_CASE("sim: arc removal follows the true arc, not the chord") {
    Setup su;
    su.machine.kind = MachineKind::Mill3;
    su.stock.type = StockType::Box;
    su.stock.min = {-2, -2, -5}; su.stock.max = {12, 12, 0};
    Tool t; t.number = 1; t.type = ToolType::EndmillFlat; t.diameter = 2;  // r=1
    ToolLibrary lib; lib.tools = {t};
    Operation op; op.id = "a"; op.tool_number = 1; su.operations = {op};
    // quarter arc (10,0) -> (0,10) about the origin, CCW at depth -2. Chord is x+y=10;
    // the arc's 45° midpoint (7.07,7.07) sits 2.93mm off the chord — beyond the 1mm tool.
    Toolpath tp; tp.op_id = "a"; tp.tool_number = 1;
    Move start; start.kind = MoveKind::Rapid; start.to = {10, 0, -2};
    Move arc; arc.kind = MoveKind::Arc; arc.to = {0, 10, -2}; arc.center = {0, 0, -2};
    arc.ccw = true; arc.feed = 200;
    tp.moves = {start, arc};
    SimResult r = simulate_setup(su, lib, {tp}, TriMesh{}, SimOptions{});
    REQUIRE(r.ok);
    // the arc mid-bulge is cut to depth; a chord sweep would leave it at the stock top (0)
    double mid = 7.0710678;
    CHECK(r.remaining.height_at(mid, mid) < -1.0);
    // a point just outside the arc (larger radius) is untouched -> stays at the top
    CHECK(r.remaining.height_at(9.0, 9.0) > -0.5);
    CHECK(r.removed_volume_mm3 > 0);
}

// Turning-sim coverage. A lathe roughing pass on cylindrical stock must register
// real radial removal (the top-down dexel can't; the axisymmetric branch does).
TEST_CASE("sim: turning roughing removes stock volume") {
    Setup su;
    su.machine.kind = MachineKind::Lathe;
    su.stock.type = StockType::Cylinder;
    su.stock.base = {0, 0, 0}; su.stock.radius = 12; su.stock.height = 30;  // Ø24 x 30 bar
    Tool t; t.number = 1; t.type = ToolType::TurningGeneral;
    ToolLibrary lib; lib.tools = {t};
    Operation op; op.id = "tr"; op.type = OpType::TurnRough; op.tool_number = 1;
    op.stepdown = 1.5; op.stock_to_leave = 0.3;
    // rough the Ø24 bar down toward radius 6 (Ø12) over its full length
    op.geometry["profile"] = json::array({json::array({0, 6}), json::array({30, 6})});
    su.operations = {op};
    OpContext ctx; ctx.machine = su.machine; ctx.stock = su.stock; ctx.tool = t;
    ctx.material_id = "steel_mild";
    GenResult g = generate(op, ctx);
    REQUIRE(g.ok);
    SimResult r = simulate_setup(su, lib, {g.path}, TriMesh{}, SimOptions{});
    REQUIRE(r.ok);
    CHECK(r.removed_volume_mm3 > 0);
    CHECK(r.machined_fraction > 0.3);         // ~0.72: π6.3²·30 remains of π12²·30
    CHECK(r.remaining_volume_mm3 < r.stock_volume_mm3);
}

// ── holder/shank collision ────────────────────────────────────────────────────

// build a deep narrow-pocket job whose walls out-reach the tool's flute length, so
// the non-cutting shank/holder must crash into them.
static std::vector<Toolpath> deep_pocket_job(Setup& su, ToolLibrary& lib, double depth) {
    su = Setup{};
    su.machine.kind = MachineKind::Mill3;
    su.stock.type = StockType::Box;
    su.stock.min = {-15, -15, -(depth + 1)}; su.stock.max = {15, 15, 0};
    Tool t; t.number = 1; t.type = ToolType::EndmillFlat; t.diameter = 6;
    t.flute_length = 20; t.shoulder_length = 25; t.shank_diameter = 6; t.holder_diameter = 32;
    lib = ToolLibrary{}; lib.tools = {t};
    Operation op; op.id = "dp"; op.type = OpType::Pocket2D; op.tool_number = 1;
    op.heights.top = 0; op.heights.bottom = -depth; op.stepdown = 3; op.stepover = 3;
    op.geometry["regions"] = json::array({to_json(square(0, 0, 8))});   // 16x16 pocket
    su.operations = {op};
    OpContext ctx; ctx.machine = su.machine; ctx.stock = su.stock; ctx.tool = t;
    ctx.material_id = "aluminum";
    return {generate(op, ctx).path};
}

// deep pocket: 30mm > the 25mm shoulder, so the 32mm holder dips below the stock top
// and hits the surrounding walls — a crash the tip-only sim (check_holder off) misses.
TEST_CASE("sim: holder collides on a deep narrow pocket") {
    Setup su; ToolLibrary lib;
    auto tps = deep_pocket_job(su, lib, 30.0);

    SimResult off = simulate_setup(su, lib, tps, TriMesh{}, SimOptions{});
    REQUIRE(off.ok);
    CHECK(off.holder_collisions == 0);        // default: holder check disabled

    SimOptions so; so.check_holder = true;
    SimResult on = simulate_setup(su, lib, tps, TriMesh{}, so);
    REQUIRE(on.ok);
    CHECK(on.holder_collisions > 0);          // shank/holder crashes into the deep walls
    bool warned = false;
    for (auto& w : on.warnings) if (w.find("holder") != std::string::npos) warned = true;
    CHECK(warned);
}

// shallow pocket: 4mm « 20mm flute length, the whole non-cutting body stays clear.
TEST_CASE("sim: holder clears a shallow pocket (no false positive)") {
    Setup su; ToolLibrary lib;
    auto tps = deep_pocket_job(su, lib, 4.0);
    SimOptions so; so.check_holder = true;
    SimResult r = simulate_setup(su, lib, tps, TriMesh{}, so);
    REQUIRE(r.ok);
    CHECK(r.holder_collisions == 0);
}

// ── session + RPC tests (Phase 6) ────────────────────────────────────────────
TEST_CASE("session: new / apply_ops / generate / post / undo / save+open") {
    json nw = cam_new(json{{"name", "JobA"}, {"post", "fanuc"}});
    std::string doc = nw["doc_id"].get<std::string>();
    CHECK(nw["tree"]["name"] == "JobA");

    // build a setup + tool + contour op via ops
    json ops = json::array();
    ops.push_back(json{{"op", "add_tool"}, {"tool", json{{"number", 1}, {"type", "endmill_flat"}, {"diameter", 6}, {"flutes", 3}}}});
    json setup = json{{"name", "S1"}, {"machine", json{{"kind", "mill3"}}},
                      {"stock", json{{"type", "box"}, {"min", {-25,-25,-10}}, {"max", {25,25,0}}, {"material", "aluminum"}}}};
    ops.push_back(json{{"op", "add_setup"}, {"setup", setup}, {"ref", "S"}});
    json apply1 = cam_apply_ops(doc, -1, ops);
    std::string sid = apply1["id_map"]["S"].get<std::string>();
    CHECK(apply1["revision"].get<long>() == 2);

    json contour = json{{"type", "contour2d"}, {"tool_number", 1}, {"comp_side", "left"},
                        {"heights", json{{"top", 0}, {"bottom", -4}}}, {"stepdown", 2},
                        {"geometry", json{{"regions", json::array({to_json(square(0,0,10))})}}}};
    json apply2 = cam_apply_ops(doc, 2, json::array({json{{"op", "add_operation"}, {"setup_id", sid}, {"operation", contour}, {"ref", "O"}}}));
    CHECK(apply2["revision"].get<long>() == 3);

    // generate
    json gen = cam_generate(doc, json::object());
    CHECK(gen["toolpaths"].size() == 1);
    CHECK(gen["stats"]["count"].get<int>() == 1);
    // the same without the moves, for a caller that only reads the totals
    json full = gen["toolpaths"][0];
    json brief = cam_generate(doc, json{{"include_moves", false}})["toolpaths"][0];
    CHECK(brief["move_count"] == full["moves"].size());
    int counted = 0;
    for (const auto& kind : brief["moves_by_kind"]) counted += kind.get<int>();
    CHECK(counted == (int)full["moves"].size());
    CHECK(brief["moves_by_kind"]["cut"].get<int>() > 0);
    full.erase("moves");
    brief.erase("move_count");
    brief.erase("moves_by_kind");
    CHECK(brief == full);

    // post
    json post = cam_post(doc, json{{"dialect", "grbl"}});
    CHECK(post["ok"].get<bool>());
    CHECK(post["gcode"].get<std::string>().find("G21") != std::string::npos);

    // tree + stats
    json tr = cam_tree(doc);
    CHECK(tr["stats"]["operations"].get<int>() == 1);
    CHECK(tr["stats"]["tools"].get<int>() == 1);

    // undo removes the operation
    json un = cam_undo(doc);
    CHECK(cam_tree(doc)["stats"]["operations"].get<int>() == 0);
    json re = cam_redo(doc);
    CHECK(cam_tree(doc)["stats"]["operations"].get<int>() == 1);

    // save + open round-trip (portable temp path — /tmp doesn't exist on Windows)
    std::string path = (std::filesystem::temp_directory_path() / "chudware_test.cam+").string();
    json sv = cam_save(doc, path);
    CHECK(sv["path"] == path);
    json op2 = cam_open(path);
    std::string doc2 = op2["doc_id"].get<std::string>();
    CHECK(cam_tree(doc2)["stats"]["operations"].get<int>() == 1);

    // stale revision guard
    bool threw = false;
    try { cam_apply_ops(doc, 99, json::array()); } catch (const OpError& e) { threw = (e.code == "stale_revision"); }
    CHECK(threw);

    CHECK(cam_close(doc));
    CHECK(cam_close(doc2));
}

namespace {
struct CamArchiveFixture {
    std::filesystem::path directory = std::filesystem::temp_directory_path() /
        ("chudware-cam-archive-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::path path = directory / "fixture.cam+";

    CamArchiveFixture() { REQUIRE(std::filesystem::create_directory(directory)); }
    ~CamArchiveFixture() {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    void write(const std::string& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        REQUIRE(out.good());
    }
};

std::string cam_fixture_zip(const std::vector<std::pair<std::string, std::string>>& entries,
                            mz_uint level = MZ_DEFAULT_COMPRESSION) {
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_heap(&zip, 0, 0));
    for (const auto& [name, bytes] : entries)
        REQUIRE(mz_zip_writer_add_mem(&zip, name.c_str(), bytes.data(), bytes.size(), level));
    void* bytes = nullptr;
    std::size_t size = 0;
    REQUIRE(mz_zip_writer_finalize_heap_archive(&zip, &bytes, &size));
    std::string result(static_cast<const char*>(bytes), size);
    mz_free(bytes);
    mz_zip_writer_end(&zip);
    return result;
}

std::size_t cam_zip_directory(const std::string& bytes) {
    const auto pos = bytes.find(std::string("PK\x01\x02", 4));
    REQUIRE(pos != std::string::npos);
    return pos;
}

void cam_zip_u32(std::string& bytes, std::size_t at, std::uint32_t value) {
    REQUIRE(at + 4 <= bytes.size());
    for (unsigned i = 0; i < 4; ++i)
        bytes[at + i] = static_cast<char>((value >> (8 * i)) & 0xff);
}
}  // namespace

TEST_CASE("session: CAM archives reopen from a UTF-8 directory and filename") {
    CamArchiveFixture fixture;
    const auto directory = fixture.directory / std::filesystem::u8path(u8"Führung");
    REQUIRE(std::filesystem::create_directory(directory));
    const auto file = directory / std::filesystem::u8path(u8"軸.cam+");
    const std::string path = file.u8string();
    const std::string doc = cam_new({{"name", "Fixture"}}).at("doc_id");
    REQUIRE(cam_save(doc, path).at("path") == path);
    REQUIRE(cam_close(doc));
    REQUIRE(std::filesystem::is_regular_file(file));
    const auto reopened = cam_open(path);
    CHECK(reopened.at("tree").at("name") == "Fixture");
    CHECK(cam_close(reopened.at("doc_id").get<std::string>()));
}

TEST_CASE("session: a CAM job stores its part by file and finds it on another OS") {
    // contracts/doc_ops.md §45: the part's session doc_id means nothing after a restart.
    namespace fs = std::filesystem;
    CamArchiveFixture fixture;
    const auto proj = fixture.directory / "proj";
    fs::create_directories(proj / "parts");
    fs::create_directories(proj / "cam");
    std::ofstream(proj / "parts" / "bracket.step+") << "x";
    const auto job_file = proj / "cam" / "bracket.cam+";
    const std::string doc = cam_new({{"name", "Bracket"},
                                     {"part", {{"doc_id", "doc7"}, {"name", "Bracket"}}}})
                                .at("doc_id");
    REQUIRE(cam_save(doc, job_file.string(), (proj / "parts" / "bracket.step+").string())
                .at("path") == job_file.string());
    REQUIRE(cam_close(doc));
    const json stored = json::parse(read_zip_member(job_file.string(), "job.json", "test"));
    CHECK(stored.at("part").at("path") == "../parts/bracket.step+");
    CHECK_FALSE(stored.at("part").contains("doc_id"));
    CHECK(stored.at("part").at("name") == "Bracket");

    // The project folder, saved on Windows, copied to another computer.
    auto fixed = stored;
    fixed["part"]["path"] = "..\\Parts\\Bracket.step+";
    fixed["part"]["doc_id"] = "doc7";
    {
        mz_zip_archive zip;
        std::memset(&zip, 0, sizeof(zip));
        REQUIRE(mz_zip_writer_init_file(&zip, job_file.string().c_str(), 0));
        const std::string data = fixed.dump();
        REQUIRE(mz_zip_writer_add_mem(&zip, "job.json", data.data(), data.size(), 0));
        REQUIRE(mz_zip_writer_finalize_archive(&zip));
        mz_zip_writer_end(&zip);
    }
    const auto copy = fixture.directory / "Copy of proj";
    fs::copy(proj, copy, fs::copy_options::recursive);
    const json reopened = cam_open((copy / "cam" / "bracket.cam+").string());
    const json part = reopened.at("tree").at("part");
    CHECK(part.at("found") == true);
    CHECK_FALSE(part.contains("doc_id"));
    CHECK(fs::equivalent(fs::u8path(part.at("path").get<std::string>()),
                         copy / "parts" / "bracket.step+"));
    const std::string reopened_id = reopened.at("doc_id").get<std::string>();
    // Saving again writes the portable form without the transient flag.
    cam_save(reopened_id, (copy / "cam" / "bracket.cam+").string());
    const json resaved =
        json::parse(read_zip_member((copy / "cam" / "bracket.cam+").string(), "job.json", "test"));
    CHECK(resaved.at("part").at("path") == "../parts/bracket.step+");
    CHECK_FALSE(resaved.at("part").contains("found"));
    CHECK(cam_close(reopened_id));
}

TEST_CASE("session: CAM archives admit metadata and bound actual inflate before publication") {
    CamArchiveFixture fixture;
    const json original = cam_new({{"name", "still open"}});
    const std::string doc = original.at("doc_id").get<std::string>();
    const long next_seq = std::stol(doc.substr(3)) + 1;
    const std::string next_id = "cam" + std::to_string(next_seq);
    auto refused = [&](const char* message) {
        bool rejected = false;
        try {
            cam_open(fixture.path.string());
        } catch (const OpError& error) {
            rejected = error.code == "io_error" &&
                std::string(error.what()).find(message) != std::string::npos;
        }
        CHECK(rejected);
        CHECK(cam_tree(doc).at("tree") == original.at("tree"));
        CHECK_FALSE(cam_close(next_id));
    };
    auto refuse_bytes = [&](const std::string& bytes, const char* message) {
        fixture.write(bytes);
        refused(message);
    };

    std::string bytes = cam_fixture_zip({{"job.json", R"({"name":"budget"})"}});
    cam_zip_u32(bytes, cam_zip_directory(bytes) + 24, 256 * 1024 * 1024);
    refuse_bytes(bytes, "entry byte limit");
    bytes = cam_fixture_zip({{"notes", "a"}, {"job.json", "{}"}});
    cam_zip_u32(bytes, cam_zip_directory(bytes) + 24, 64 * 1024 * 1024 + 1);
    refuse_bytes(bytes, "entry byte limit");
    refuse_bytes(cam_fixture_zip({{"job.json", std::string(1024 * 1024, ' ')}}),
                 "compression ratio");
    refuse_bytes(cam_fixture_zip({{"JOB.JSON", "{}"}}), "no job.json");
    refuse_bytes(cam_fixture_zip({{"job.json", "{}"}, {"job.json", "{}"}}), "duplicate");
    refuse_bytes(cam_fixture_zip({{"job.json", "{}"}, {"JOB.JSON", "{}"}}), "case-aliased");
    refuse_bytes(cam_fixture_zip({{"job.json", "{}"}}).substr(0, 20), "invalid");

    bytes = cam_fixture_zip({{"job.json", "{\"name\":\"" + std::string(4096, 'a') + "\"}"}});
    cam_zip_u32(bytes, cam_zip_directory(bytes) + 24, 1);
    refuse_bytes(bytes, "cannot inflate");
    bytes = cam_fixture_zip({{"job.json", "{\"name\":\"crc\"}"}});
    bytes[cam_zip_directory(bytes) + 16] ^= 1;
    refuse_bytes(bytes, "cannot inflate");
    bytes = cam_fixture_zip({{"job.json", "{\"name\":\"truncated\"}"}});
    const auto central = cam_zip_directory(bytes);
    const auto compressed = static_cast<unsigned char>(bytes[central + 20]);
    REQUIRE(compressed > 1);
    cam_zip_u32(bytes, central + 20, compressed - 1);
    refuse_bytes(bytes, "cannot inflate");

    std::vector<std::pair<std::string, std::string>> many{{"job.json", "{}"}};
    for (int i = 0; i < 4096; ++i) many.emplace_back("entry-" + std::to_string(i), "");
    refuse_bytes(cam_fixture_zip(many), "entry count");

    // Aggregate claims need no aggregate payload. Pad the archive sparsely so
    // each claimed compressed span is in-bounds and below the ratio ceiling.
    bytes = cam_fixture_zip({{"job.json", R"({"name":"budget"})"},
                             {"a", std::string(128, 'a')}, {"b", std::string(128, 'b')},
                             {"c", std::string(128, 'c')}, {"d", std::string(128, 'd')}});
    std::size_t pos = 0;
    while ((pos = bytes.find(std::string("PK\x01\x02", 4), pos)) != std::string::npos) {
        cam_zip_u32(bytes, pos + 20, 350000);
        cam_zip_u32(bytes, pos + 24, 64 * 1024 * 1024);
        pos += 46;
    }
    const auto aggregate_end = bytes.find(std::string("PK\x05\x06", 4));
    REQUIRE(aggregate_end != std::string::npos);
    {
        std::ofstream out(fixture.path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(aggregate_end));
        out.seekp(1024 * 1024);
        out.write(bytes.data() + aggregate_end,
                  static_cast<std::streamsize>(bytes.size() - aggregate_end));
        REQUIRE(out.good());
    }
    refused("aggregate byte limit");

    // Sparse hostile directory: a tiny real directory, then a declared 8 MiB
    // span. The allocator refuses before miniz copies or scans that span.
    bytes = cam_fixture_zip({{"job.json", "{}"}});
    const auto directory = cam_zip_directory(bytes);
    const auto end = bytes.find(std::string("PK\x05\x06", 4));
    REQUIRE(end != std::string::npos);
    cam_zip_u32(bytes, end + 12, 8 * 1024 * 1024 + 1);
    {
        std::ofstream out(fixture.path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(end));
        out.seekp(static_cast<std::streamoff>(directory + 8 * 1024 * 1024 + 1));
        out.write(bytes.data() + end, static_cast<std::streamsize>(bytes.size() - end));
        REQUIRE(out.good());
    }
    refused("central-directory");
    {
        std::ofstream out(fixture.path, std::ios::binary | std::ios::trunc);
        out.seekp(256 * 1024 * 1024);
        out.put('\0');
        REQUIRE(out.good());
    }
    refused("archive byte limit");

    // Failed opens neither mint session ids nor alter an existing live job.
    const std::string after = cam_new({{"name", "after refusals"}}).at("doc_id");
    CHECK(after == next_id);
    CHECK(cam_close(after));
    CHECK(cam_close(doc));
}

TEST_CASE("session: CAM archive JSON work is bounded and saved recipes remain editable") {
    CamArchiveFixture fixture;
    const std::string sentinel = cam_new({{"name", "parse sentinel"}}).at("doc_id");
    const std::string next_id = "cam" + std::to_string(std::stol(sentinel.substr(3)) + 1);
    auto refused_parse = [&](const std::string& data) {
        fixture.write(cam_fixture_zip({{"job.json", data}}, MZ_NO_COMPRESSION));
        bool rejected = false;
        try {
            cam_open(fixture.path.string());
        } catch (const OpError& error) {
            rejected = error.code == "parse_error" &&
                std::string(error.what()).find("parse work limit") != std::string::npos;
        }
        CHECK(rejected);
        CHECK_FALSE(cam_close(next_id));
        CHECK(cam_tree(sentinel).at("tree").at("name") == "parse sentinel");
    };
    refused_parse("{\"post_options\":" + std::string(256, '[') + "0" +
                  std::string(256, ']') + "}");
    // 20 MB of text that would take more than 512 MB as values.
    std::string many_values = "{\"post_options\":{\"values\":[";
    for (int i = 0; i < 6800000; ++i) many_values += "{},";
    many_values += "0]}}";
    refused_parse(many_values);
    const std::string after = cam_new({{"name", "after parse refusal"}}).at("doc_id");
    CHECK(after == next_id);
    CHECK(cam_close(after));
    CHECK(cam_close(sentinel));

    Job job;
    job.id = "persistent-job";
    job.name = "Editable";
    job.post_options = {{"program_name", "Bracket"}, {"notes", "human recipe"}};
    Setup setup;
    setup.id = "setup1";
    Operation operation;
    operation.id = "contour1";
    operation.geometry = {{"regions", json::array({to_json(square(0, 0, 10))})}};
    setup.operations.push_back(operation);
    job.setups.push_back(setup);
    fixture.write(cam_fixture_zip({{"job.json", job.to_json().dump()}}));
    const std::string doc = cam_open(fixture.path.string()).at("doc_id");
    cam_apply_ops(doc, -1, json::array({{{"op", "set_job"}, {"name", "Human edit"}}}));
    cam_save(doc, fixture.path.string());
    mz_zip_archive saved{};
    REQUIRE(mz_zip_reader_init_file(&saved, fixture.path.string().c_str(), 0));
    const int index = mz_zip_reader_locate_file(&saved, "job.json", nullptr,
                                               MZ_ZIP_FLAG_CASE_SENSITIVE);
    REQUIRE(index >= 0);
    mz_zip_archive_file_stat stat{};
    REQUIRE(mz_zip_reader_file_stat(&saved, static_cast<mz_uint>(index), &stat));
    std::string data(static_cast<std::size_t>(stat.m_uncomp_size), '\0');
    REQUIRE(mz_zip_reader_extract_to_mem(&saved, static_cast<mz_uint>(index),
                                         data.data(), data.size(), 0));
    mz_zip_reader_end(&saved);
    job.name = "Human edit";
    CHECK(json::parse(data) == job.to_json());
    const std::string reopened = cam_open(fixture.path.string()).at("doc_id");
    CHECK(cam_tree(reopened).at("tree").at("name") == "Human edit");
    CHECK(cam_close(reopened));
    CHECK(cam_close(doc));
}

TEST_CASE("session: every job that is saved opens again") {
    CamArchiveFixture fixture;
    const std::string path = fixture.path.string();
    const auto bytes = [&] {
        std::ifstream in(fixture.path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const std::string doc = cam_new({{"name", "Large"}}).at("doc_id");

    // A 3D operation carries its mesh: 1.1 million numbers, more than an open took once.
    TriMesh mesh;
    constexpr int side = 350;
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) mesh.verts.push_back({x * 0.37, y * 0.41, (x * y % 7) * 0.3});
    for (int y = 0; y + 1 < side; ++y)
        for (int x = 0; x + 1 < side; ++x) {
            const int i = y * side + x;
            mesh.tris.push_back({i, i + 1, i + side});
            mesh.tris.push_back({i + 1, i + side + 1, i + side});
        }
    const json added = cam_apply_ops(doc, -1, json::array({
        {{"op", "add_tool"}, {"tool", {{"number", 1}, {"type", "endmill_ball"}, {"diameter", 4}}}},
        {{"op", "add_setup"}, {"ref", "S"}, {"setup", {{"stock", {{"type", "box"}, {"min", {0, 0, -5}}, {"max", {130, 144, 2}}}}}}}}));
    cam_apply_ops(doc, -1, json::array({
        {{"op", "add_operation"}, {"setup_id", added.at("id_map").at("S")},
         {"operation", {{"type", "parallel3d"}, {"tool_number", 1}, {"geometry", {{"mesh", to_json(mesh)}}}}}},
        {{"op", "add_operation"}, {"setup_id", added.at("id_map").at("S")},
         {"operation", {{"type", "face"}, {"tool_number", 1}}}}}));
    cam_save(doc, path);
    const std::string reopened = cam_open(path).at("doc_id");
    CHECK(cam_job_json(reopened) == cam_job_json(doc));
    CHECK(cam_close(reopened));

    // Text that packs tighter than an open admits.
    const json notes{{"notes", std::string(1 << 20, 'a')}};
    cam_apply_ops(doc, -1, json::array({{{"op", "set_post"}, {"post_options", notes}}}));
    cam_save(doc, path);
    const std::string packed = cam_open(path).at("doc_id");
    CHECK(cam_job_json(packed).at("post_options") == notes);
    CHECK(cam_close(packed));

    // What could not be opened is not written, and the file before it stays.
    json deep = 0;
    for (int i = 0; i < 200; ++i) deep = json::array({deep});
    cam_apply_ops(doc, -1, json::array({{{"op", "set_post"}, {"post_options", {{"deep", deep}}}}}));
    const std::string before = bytes();
    std::string message;
    try { cam_save(doc, path); } catch (const OpError& e) { message = e.what(); }
    CHECK(message.find("not saved") != std::string::npos);
    CHECK(bytes() == before);
    CHECK(std::distance(std::filesystem::directory_iterator(fixture.directory), {}) == 1);
    CHECK(cam_close(doc));
}

TEST_CASE("session: stale-doc + reference data RPCs") {
    bool threw = false;
    try { cam_tree("nonexistent_doc"); } catch (const OpError& e) { threw = (e.code == "unknown_doc"); }
    CHECK(threw);
    CHECK(cam_post_dialects()["dialects"].size() == 22);
    CHECK(cam_materials()["materials"].size() >= 20);
    CHECK(cam_tool_types()["tool_types"].size() > 10);
    CHECK(cam_op_types()["op_types"].size() == 32);
}

TEST_CASE("session: inline generate + post (stateless)") {
    Job job;
    job.post = "linuxcnc";
    Tool t; t.number = 1; t.type = ToolType::EndmillFlat; t.diameter = 6; t.flutes = 3;
    job.tools.tools = {t};
    Setup su; su.id = "s1"; su.machine.kind = MachineKind::Mill3;
    su.stock.type = StockType::Box; su.stock.min = {-20,-20,-5}; su.stock.max = {20,20,0};
    su.stock.material = "aluminum";
    Operation op; op.id = "o1"; op.type = OpType::Pocket2D; op.tool_number = 1;
    op.heights.top = 0; op.heights.bottom = -3; op.stepover = 3;
    op.geometry["regions"] = json::array({to_json(square(0,0,15))});
    su.operations = {op};
    job.setups = {su};
    json gen = cam_generate_inline(json{{"job", job.to_json()}, {"setup_index", 0}});
    REQUIRE(gen["toolpaths"].size() == 1);
    json post = cam_post_inline(json{{"job", job.to_json()}, {"toolpaths", gen["toolpaths"]}, {"dialect", "linuxcnc"}});
    CHECK(post["ok"].get<bool>());
    CHECK(post["gcode"].get<std::string>().size() > 50);
}

TEST_CASE("session: cam_post dialect override beats the job default (whole-job post)") {
    // job default = grbl; a per-call dialect=fanuc must produce FANUC output, not grbl.
    json nw = cam_new(json{{"name", "DialJob"}, {"post", "grbl"}});
    std::string doc = nw["doc_id"].get<std::string>();
    json setup = json{{"name", "S1"}, {"machine", json{{"kind", "mill3"}}},
                      {"stock", json{{"type", "box"}, {"min", {-10, -10, -5}}, {"max", {10, 10, 0}}, {"material", "aluminum"}}}};
    json a = cam_apply_ops(doc, -1, json::array({
        json{{"op", "add_tool"}, {"tool", json{{"number", 1}, {"type", "drill"}, {"diameter", 5}}}},
        json{{"op", "add_setup"}, {"ref", "S"}, {"setup", setup}}}));
    std::string sid = a["id_map"]["S"].get<std::string>();
    json drill = json{{"type", "drill"}, {"tool_number", 1}, {"cycle", "peck"}, {"peck", 2},
                      {"heights", json{{"top", 0}, {"bottom", -8}, {"retract", 2}}},
                      {"geometry", json{{"points", json::array({json::array({0, 0, 0})})}}}};
    cam_apply_ops(doc, a["revision"].get<long>(),
                  json::array({json{{"op", "add_operation"}, {"setup_id", sid}, {"operation", drill}}}));
    cam_generate(doc, json::object());
    // whole-job post (no setup_id) with the override
    json pf = cam_post(doc, json{{"dialect", "fanuc"}});
    std::string gf = pf["gcode"].get<std::string>();
    CHECK(gf.find("G83") != std::string::npos);   // fanuc canned peck cycle
    CHECK(gf.front() == '%');                       // fanuc % wrap
    CHECK(gf.find("GRBL") == std::string::npos);    // NOT the grbl header
    // grbl override on the same job -> long-hand (no G83)
    json pg = cam_post(doc, json{{"dialect", "grbl"}});
    CHECK(pg["gcode"].get<std::string>().find("G83") == std::string::npos);
    cam_close(doc);
}

// ── CAM-overhaul wave 1: sim frames + machine_detail ────────────────────────
namespace {
// Build a one-setup facing+pocket job in a fresh session; returns doc id.
std::string make_frames_job() {
    json nw = cam_new(json{{"name", "FramesJob"}, {"post", "grbl"}});
    std::string doc = nw["doc_id"].get<std::string>();
    json setup = json{{"name", "S1"}, {"machine", json{{"kind", "mill3"}, {"rapid_xy", 5000}, {"rapid_z", 3000}}},
                      {"stock", json{{"type", "box"}, {"min", {-20, -20, -6}}, {"max", {20, 20, 0}}, {"material", "aluminum"}}}};
    json a = cam_apply_ops(doc, -1, json::array({
        json{{"op", "add_tool"}, {"tool", json{{"number", 1}, {"type", "endmill_flat"}, {"diameter", 6}, {"flutes", 3}}}},
        json{{"op", "add_setup"}, {"ref", "S"}, {"setup", setup}}}));
    std::string sid = a["id_map"]["S"].get<std::string>();
    json face = json{{"type", "face"}, {"tool_number", 1}, {"stepover", 8},
                     {"heights", json{{"top", 0}, {"bottom", -2}}},
                     {"geometry", json{{"regions", json::array({to_json(square(0, 0, 18))})}}}};
    json pocket = json{{"type", "pocket2d"}, {"tool_number", 1}, {"stepover", 3}, {"stepdown", 2},
                       {"heights", json{{"top", -2}, {"bottom", -5}}},
                       {"geometry", json{{"regions", json::array({to_json(square(0, 0, 8))})}}}};
    cam_apply_ops(doc, a["revision"].get<long>(), json::array({
        json{{"op", "add_operation"}, {"setup_id", sid}, {"operation", face}},
        json{{"op", "add_operation"}, {"setup_id", sid}, {"operation", pocket}}}));
    return doc;
}
}  // namespace

TEST_CASE("sim: frames snapshots are equal-interval and end at the remnant (wave 1)") {
    std::string doc = make_frames_job();
    json sim = cam_simulate(doc, json{{"include_field", true}, {"options", json{{"frames", 4}}}});
    REQUIRE(sim["results"].size() == 1);
    const json& r = sim["results"][0];
    REQUIRE(r.contains("frames"));
    const size_t nframes = r["frames"].size();
    CHECK(nframes >= 4);
    CHECK(nframes <= 5);   // 4 intervals + optional final append
    double prev_t = -1;
    for (const auto& f : r["frames"]) {
        double t = f["t_s"].get<double>();
        CHECK(t > prev_t);
        prev_t = t;
    }
    // last frame field equals the full-resolution final field
    const json& lastf = r["frames"].back()["field"];
    CHECK(lastf["nx"] == r["field"]["nx"]);
    CHECK(lastf["ny"] == r["field"]["ny"]);
    CHECK(lastf["z"].get<std::vector<double>>() == r["field"]["z"].get<std::vector<double>>());
    cam_close(doc);
}

TEST_CASE("model: copies of a job share the geometry of its operations until one changes it") {
    Job job;
    job.setups.emplace_back().operations.emplace_back().geometry["contours"] = json::array({1, 2});
    Job copy = job;
    const OpGeometry &ours = job.setups[0].operations[0].geometry, &theirs = copy.setups[0].operations[0].geometry;
    CHECK(&*ours == &*theirs);  // a mesh can take tens of megabytes, and an undo step is such a copy
    copy.setups[0].operations[0].geometry["contours"] = json::array({3});
    CHECK(ours["contours"] == json::array({1, 2}));
    CHECK(theirs["contours"] == json::array({3}));
}

TEST_CASE("session: packed moves are the moves, and a digest stands in for the program") {
    std::string doc = make_frames_job();
    const json full = cam_generate(doc, json::object())["toolpaths"];
    const json packed = cam_generate(doc, json{{"pack_moves", true}})["toolpaths"];
    REQUIRE(packed.size() == full.size());
    for (size_t t = 0; t < full.size(); ++t) {
        const json &moves = full[t]["moves"], &flat = packed[t]["packed_moves"];
        CHECK_FALSE(packed[t].contains("moves"));
        REQUIRE(flat["kinds"].get<std::string>().size() == moves.size());
        REQUIRE(flat["to"].size() == moves.size() * 3);
        std::vector<double> feeds;
        for (size_t i = 0; i < flat["feeds"].size(); i += 2)
            feeds.insert(feeds.end(), flat["feeds"][i].get<size_t>(), flat["feeds"][i + 1].get<double>());
        REQUIRE(feeds.size() == moves.size());
        for (size_t i = 0; i < moves.size(); ++i) {
            CHECK(json::array({flat["to"][3 * i], flat["to"][3 * i + 1], flat["to"][3 * i + 2]}) == moves[i]["to"]);
            CHECK(feeds[i] == moves[i].value("feed", 0.0));
        }
    }

    const json posted = cam_post(doc, json::object());
    json brief = cam_post(doc, json{{"include_gcode", false}});
    CHECK_FALSE(brief.contains("gcode"));
    CHECK(brief["gcode_digest"]["lines"] == posted["line_count"]);
    brief.erase("gcode_digest");
    brief["gcode"] = posted["gcode"];
    CHECK(brief == posted);
    cam_close(doc);

    const json digest = gcode_digest("T1 M06 (X999 F9)\nX5\ng00 x-1.5 Y+2 ; Z9\nG1 Z-.5 F300\nX4 F120.5\nM60 G10 X1.2.3");
    CHECK(digest == json{{"lines", 6}, {"tool_changes", 1}, {"feed_min", 120.5}, {"feed_max", 300.0},
                         {"bounds", {{"x", {-1.5, 4.0}}, {"y", {2.0, 2.0}}, {"z", {-0.5, -0.5}}}}});
}

TEST_CASE("sim: frames=0 emits no frames key (back-compat)") {
    std::string doc = make_frames_job();
    json sim = cam_simulate(doc, json::object());
    CHECK_FALSE(sim["results"][0].contains("frames"));
    cam_close(doc);
}

TEST_CASE("sim: giant frame request clamps to 64 and flags frames_clamped") {
    std::string doc = make_frames_job();
    json sim = cam_simulate(doc, json{{"options", json{{"frames", 500}}}});
    const json& r = sim["results"][0];
    REQUIRE(r.contains("frames"));
    CHECK(r["frames"].size() <= 64);
    CHECK(r.value("frames_clamped", false));
    cam_close(doc);
}

TEST_CASE("session: cam_tree exposes machine_detail with rapid rates (wave 1)") {
    std::string doc = make_frames_job();
    json tr = cam_tree(doc);
    REQUIRE(tr["tree"]["setups"].size() == 1);
    CHECK(tr["tree"]["setups"][0].contains("machine_detail"));
    CHECK(tr["tree"]["setups"][0]["machine_detail"]["rapid_xy"].get<double>() == doctest::Approx(5000));
    cam_close(doc);
}


namespace {
// A corner-heavy "star/gear" pocket: an irregular star with sharp acute-angle
// spikes and reflex notches (no right angles anywhere, unlike a rectangular
// pocket, whose corners cap the naive same-vertex ring-to-ring gap at a
// modest sqrt(2)*stepover -- comfortably under the 1.5x-stepover threshold).
// Concentric offsetting of a sharp, irregular polygon like this shifts the
// offset loop's canonical start vertex a lot between adjacent levels, so a
// naive direct feed_to link between rings can jump much further than the
// radial stepover, unlike a smooth/convex pocket where corresponding start
// vertices stay close together across levels.
Region star_notch_pocket() {
    Region r;
    Path2& p = r.outer;
    const int n = 9;
    const double r_out[9] = {18, 15, 19, 14, 20, 13, 17, 16, 19.5};
    const double r_in[9]  = {5, 7, 4.5, 6.5, 4, 7.5, 5.5, 6, 4.8};
    for (int i = 0; i < n; ++i) {
        double a_out = 2.0 * M_PI * (i + 0.15) / n;
        double a_in  = 2.0 * M_PI * (i + 0.55) / n;
        p.push_back({r_out[i] * std::cos(a_out), r_out[i] * std::sin(a_out)});
        p.push_back({r_in[i] * std::cos(a_in), r_in[i] * std::sin(a_in)});
    }
    return r;
}
bool has_warning_containing(const std::vector<std::string>& warnings, const std::string& needle) {
    for (auto& w : warnings) if (w.find(needle) != std::string::npos) return true;
    return false;
}
}  // namespace

TEST_CASE("op: adaptive arc-blend linking bounds ring-transition engagement on a corner-heavy pocket") {
    OpContext ctx = mill_ctx(2.0);   // small tool so the comb's narrow channels stay resolvable
    Operation op;
    op.type = OpType::Adaptive2D;
    op.heights.top = 0; op.heights.bottom = -2;   // shallow: one Z level, isolates ring linking
    op.stepover = 0.6;
    op.geometry["regions"] = json::array({to_json(star_notch_pocket())});

    // Arc-blend ON (default): nearest-vertex rotation + tangent-arc link keeps
    // every ring transition close to the radial stepover -> no warning.
    op.arc_blend_linking = true;
    GenResult on = gen_adaptive2d(op, ctx);
    REQUIRE(on.ok);
    CHECK(on.path.cut_length > 0);
    CHECK_FALSE(has_warning_containing(on.warnings, "ring-transition engagement exceeds"));

    // Arc-blend OFF: plain concentric-offset linking (direct feed_to at whatever
    // vertex each ring's offset loop starts at) -> the comb's uneven topology
    // produces at least one over-engagement ring transition -> warning present.
    op.arc_blend_linking = false;
    GenResult off = gen_adaptive2d(op, ctx);
    REQUIRE(off.ok);
    CHECK(off.path.cut_length > 0);
    CHECK(has_warning_containing(off.warnings, "ring-transition engagement exceeds"));

    // Confirm ring transitions are actually arc moves with arc-blend ON (not
    // just a smaller straight-line gap) -- the headline deliverable.
    CHECK(count_kind(on.path, MoveKind::Arc) > count_kind(off.path, MoveKind::Arc));
}

// ── CAM-overhaul wave 2: MachineDB + cam_feeds + cam_audit ───────────────────
namespace {
// Pocket + drill job for audit tests (two tools).
std::string make_audit_job() {
    json nw = cam_new(json{{"name", "AuditJob"}, {"post", "grbl"}});
    std::string doc = nw["doc_id"].get<std::string>();
    json setup = json{{"name", "S1"},
                      {"machine", json{{"kind", "mill3"}, {"rapid_xy", 5000}, {"rapid_z", 3000},
                                       {"max_rpm", 15000}, {"min_rpm", 100}, {"max_feed", 5000}}},
                      {"stock", json{{"type", "box"}, {"min", {-20, -20, -6}}, {"max", {20, 20, 0}},
                                     {"material", "aluminum"}}}};
    json a = cam_apply_ops(doc, -1, json::array({
        json{{"op", "add_tool"}, {"tool", json{{"number", 1}, {"type", "endmill_flat"},
                                               {"diameter", 6}, {"flutes", 3}, {"name", "EM6"}}}},
        json{{"op", "add_tool"}, {"tool", json{{"number", 2}, {"type", "drill"},
                                               {"diameter", 3}, {"flutes", 2}, {"name", "D3"}}}},
        json{{"op", "add_setup"}, {"ref", "S"}, {"setup", setup}}}));
    std::string sid = a["id_map"]["S"].get<std::string>();
    json pocket = json{{"type", "pocket2d"}, {"tool_number", 1}, {"stepover", 3}, {"stepdown", 2},
                       {"feed", 600}, {"rpm", 8000},
                       {"heights", json{{"top", 0}, {"bottom", -4}}},
                       {"geometry", json{{"regions", json::array({to_json(square(0, 0, 8))})}}}};
    json drill = json{{"type", "drill"}, {"tool_number", 2}, {"feed", 200}, {"rpm", 4000},
                      {"heights", json{{"top", 0}, {"bottom", -5}}},
                      {"geometry", json{{"points", json::array({json::array({5.0, 5.0})})}}}};
    cam_apply_ops(doc, a["revision"].get<long>(), json::array({
        json{{"op", "add_operation"}, {"setup_id", sid}, {"operation", pocket}},
        json{{"op", "add_operation"}, {"setup_id", sid}, {"operation", drill}}}));
    return doc;
}


// Bump the first absolute X word at/after the first G1 motion (modal output may put
// the X word on its own line) past a large value (round-trip fail).
std::string tamper_x_extent(std::string gcode, double x_abs) {
    std::istringstream in(gcode);
    std::ostringstream out;
    std::string line;
    bool saw_g1 = false;
    bool done = false;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "X%.3f", x_abs);
    while (std::getline(in, line)) {
        if (line.find("G1") != std::string::npos || line.find("G01") != std::string::npos)
            saw_g1 = true;
        if (saw_g1 && !done) {
            auto xpos = line.find('X');
            if (xpos != std::string::npos) {
                size_t i = xpos + 1;
                size_t j = i;
                if (j < line.size() && (line[j] == '+' || line[j] == '-')) ++j;
                while (j < line.size() && (std::isdigit(static_cast<unsigned char>(line[j])) || line[j] == '.')) ++j;
                line.replace(xpos, j - xpos, buf);
                done = true;
            }
        }
        out << line << "\n";
    }
    return out.str();
}
}  // namespace

TEST_CASE("audit: generated+posted pocket/drill job is ok with stats (wave 2)") {
    std::string doc = make_audit_job();
    json gen = cam_generate(doc, json::object());
    REQUIRE(gen["toolpaths"].size() >= 1);
    // fanuc (not grbl) so the posted program carries T words — grbl's post suppresses
    // them, so stats.tools_used would be legitimately empty there.
    json post = cam_post(doc, json{{"dialect", "fanuc"}});
    REQUIRE(post["ok"].get<bool>());
    REQUIRE(post["gcode"].get<std::string>().size() > 20);

    json a = cam_audit(doc, json{{"dialect", "fanuc"}, {"machine", "benchtop_vmc"}});
    CHECK(a["schema"] == "aicad.cam_audit/1");
    CHECK(a["ok"].get<bool>());
    CHECK(a["errors"].empty());
    CHECK(a["stats"]["lines"].get<int>() > 0);
    CHECK(a["stats"]["tools_used"].is_array());
    CHECK(a["stats"]["tools_used"].size() >= 1);
    CHECK(a["stats"].contains("bounds"));
    CHECK(a["stats"]["bounds"].contains("x"));
    CHECK(a["stats"].contains("feed_range_mm_min"));
    CHECK(a["stats"]["feed_range_mm_min"].is_array());
    CHECK(a["provenance"]["source"] == "cam_post");
    CHECK(a["provenance"]["dialect"] == "fanuc");
    cam_close(doc);
}

TEST_CASE("audit: F above profile max_feed fails with feed error (wave 2)") {
    std::string doc = make_audit_job();
    json post = cam_post(doc, json{{"dialect", "grbl"}});
    std::string g = post["gcode"].get<std::string>();
    // Inject an over-limit feed word.
    g = "F99999\n" + g;
    json a = cam_audit(doc, json{{"gcode", g}, {"dialect", "grbl"}, {"machine", "benchtop_vmc"}});
    CHECK_FALSE(a["ok"].get<bool>());
    bool feed_err = false;
    for (auto& e : a["errors"]) {
        std::string s = e.get<std::string>();
        if (s.find("feed") != std::string::npos || s.find("F") != std::string::npos) feed_err = true;
    }
    CHECK(feed_err);
    cam_close(doc);
}

TEST_CASE("audit: unknown T fails (wave 2)") {
    std::string doc = make_audit_job();
    json post = cam_post(doc, json{{"dialect", "grbl"}});
    std::string g = post["gcode"].get<std::string>();
    g = "T99 M6\n" + g;
    json a = cam_audit(doc, json{{"gcode", g}, {"dialect", "grbl"}, {"machine", "benchtop_vmc"}});
    CHECK_FALSE(a["ok"].get<bool>());
    bool tool_err = false;
    for (auto& e : a["errors"]) {
        if (e.get<std::string>().find("T99") != std::string::npos ||
            e.get<std::string>().find("tool") != std::string::npos) tool_err = true;
    }
    CHECK(tool_err);
    cam_close(doc);
}

TEST_CASE("audit: G20 fails units check (wave 2)") {
    std::string doc = make_audit_job();
    json post = cam_post(doc, json{{"dialect", "grbl"}});
    std::string g = "G20\n" + post["gcode"].get<std::string>();
    json a = cam_audit(doc, json{{"gcode", g}, {"dialect", "grbl"}, {"machine", "benchtop_vmc"}});
    CHECK_FALSE(a["ok"].get<bool>());
    bool units = false;
    for (auto& e : a["errors"])
        if (e.get<std::string>().find("G20") != std::string::npos) units = true;
    CHECK(units);
    cam_close(doc);
}

TEST_CASE("audit: tampered X extent fails round-trip (wave 2)") {
    std::string doc = make_audit_job();
    cam_generate(doc, json::object());
    json post = cam_post(doc, json{{"dialect", "grbl"}});
    std::string g = tamper_x_extent(post["gcode"].get<std::string>(), 5000.0);
    json a = cam_audit(doc, json{{"gcode", g}, {"dialect", "grbl"}, {"machine", "benchtop_vmc"}});
    CHECK_FALSE(a["ok"].get<bool>());
    bool rt = false;
    for (auto& e : a["errors"]) {
        std::string s = e.get<std::string>();
        if (s.find("round-trip") != std::string::npos || s.find("envelope") != std::string::npos)
            rt = true;
    }
    CHECK(rt);
    cam_close(doc);
}

TEST_CASE("session: cam_machines lists presets including tormach_770 (wave 2)") {
    json m = cam_machines();
    REQUIRE(m.contains("machines"));
    CHECK(m["machines"].size() >= 5);
    bool found = false;
    for (auto& row : m["machines"])
        if (row.value("id", std::string()) == "tormach_770") found = true;
    CHECK(found);
    // Contract shape keys present on first record.
    const json& r0 = m["machines"][0];
    CHECK(r0.contains("travel_mm"));
    CHECK(r0.contains("rapid_xy_mm_min"));
    CHECK(r0.contains("max_feed_mm_min"));
    CHECK(r0.contains("post_dialect"));
}

TEST_CASE("session: cam_feeds aluminum/endmill nonzero and unknown material errors (wave 2)") {
    std::string doc = make_audit_job();
    json f = cam_feeds(doc, json{{"tool_number", 1}, {"material", "aluminum"}, {"operation", "roughing"}});
    CHECK(f["rpm"].get<double>() > 0);
    CHECK(f["feed"].get<double>() > 0);
    CHECK(f["stepover"].get<double>() > 0);

    bool threw = false;
    try {
        cam_feeds(doc, json{{"tool_number", 1}, {"material", "unobtanium_xyz"}});
    } catch (const OpError& oe) {
        threw = true;
        CHECK(oe.code == "unknown_material");
        std::string msg = oe.what();
        CHECK(msg.find("unobtanium_xyz") != std::string::npos);
        CHECK(msg.find("aluminum") != std::string::npos);  // lists valid ids
    }
    CHECK(threw);
    cam_close(doc);
}

TEST_CASE("MachineDB: five built-ins match machines.json (wave 2)") {
    std::ifstream fh(chudware::source::path("services/research/data/machines.json"));
    REQUIRE_MESSAGE(fh.good(), "machines.json not found in services/research/data");
    json doc = json::parse(fh, nullptr, /*allow_exceptions=*/false);
    REQUIRE_FALSE(doc.is_discarded());
    REQUIRE(doc.contains("machines"));

    json core = MachineDB::builtin().to_json();
    REQUIRE(core["machines"].size() >= 5);

    auto by_id = [](const json& arr, const std::string& id) -> const json* {
        for (const auto& r : arr)
            if (r.value("id", std::string()) == id) return &r;
        return nullptr;
    };

    for (const auto& expect : doc["machines"]) {
        std::string id = expect["id"].get<std::string>();
        const json* got = by_id(core["machines"], id);
        REQUIRE_MESSAGE(got != nullptr, ("missing built-in " + id).c_str());
        CHECK((*got)["kind"] == expect["kind"]);
        CHECK((*got)["label"] == expect["label"]);
        CHECK((*got)["post_dialect"] == expect["post_dialect"]);
        CHECK((*got)["max_rpm"].get<double>() == doctest::Approx(expect["max_rpm"].get<double>()));
        CHECK((*got)["min_rpm"].get<double>() == doctest::Approx(expect["min_rpm"].get<double>()));
        CHECK((*got)["max_feed_mm_min"].get<double>() ==
              doctest::Approx(expect["max_feed_mm_min"].get<double>()));
        CHECK((*got)["rapid_xy_mm_min"].get<double>() ==
              doctest::Approx(expect["rapid_xy_mm_min"].get<double>()));
        CHECK((*got)["rapid_z_mm_min"].get<double>() ==
              doctest::Approx(expect["rapid_z_mm_min"].get<double>()));
        CHECK((*got)["tool_change_s"].get<double>() ==
              doctest::Approx(expect["tool_change_s"].get<double>()));
        CHECK((*got)["accel_mm_s2"].get<double>() ==
              doctest::Approx(expect["accel_mm_s2"].get<double>()));
        REQUIRE((*got)["travel_mm"].size() == 3);
        REQUIRE(expect["travel_mm"].size() == 3);
        for (int i = 0; i < 3; ++i)
            CHECK((*got)["travel_mm"][i].get<double>() ==
                  doctest::Approx(expect["travel_mm"][i].get<double>()));
    }
}

// ── Wave 5: rest stock from_sim, tool re-change warnings ─────────────────────
TEST_CASE("session: set_stock from_sim carries remaining mesh to second setup (wave 5)") {
    json nw = cam_new(json{{"name", "RestStock"}, {"post", "grbl"}});
    std::string doc = nw["doc_id"].get<std::string>();
    json setup1 = json{{"name", "S1"}, {"machine", json{{"kind", "mill3"}}},
                       {"stock", json{{"type", "box"}, {"min", {-20, -20, -6}}, {"max", {20, 20, 0}},
                                      {"material", "aluminum"}}}};
    json a = cam_apply_ops(doc, -1, json::array({
        json{{"op", "add_tool"}, {"tool", json{{"number", 1}, {"type", "endmill_flat"},
                                               {"diameter", 10}, {"flutes", 4}}}},
        json{{"op", "add_setup"}, {"ref", "S1"}, {"setup", setup1}}}));
    std::string sid1 = a["id_map"]["S1"].get<std::string>();
    json face = json{{"type", "face"}, {"tool_number", 1}, {"stepover", 8},
                     {"heights", json{{"top", 0}, {"bottom", -1.5}}},
                     {"geometry", json{{"regions", json::array({to_json(square(0, 0, 18))})}}}};
    cam_apply_ops(doc, a["revision"].get<long>(), json::array({
        json{{"op", "add_operation"}, {"setup_id", sid1}, {"operation", face}}}));
    json sim = cam_simulate(doc, json{{"setup_id", sid1}});
    REQUIRE(sim["results"].size() == 1);

    json setup2 = json{{"name", "S2"}, {"machine", json{{"kind", "mill3"}}},
                       {"stock", json{{"type", "box"}, {"min", {-20, -20, -6}}, {"max", {20, 20, 0}}}}};
    json a2 = cam_apply_ops(doc, -1, json::array({
        json{{"op", "add_setup"}, {"ref", "S2"}, {"setup", setup2}}}));
    std::string sid2 = a2["id_map"]["S2"].get<std::string>();
    cam_apply_ops(doc, a2["revision"].get<long>(), json::array({
        json{{"op", "set_stock"}, {"setup_id", sid2},
             {"stock", json{{"type", "from_sim"}, {"setup_id", sid1}}}}}));

    json tr = cam_tree(doc);
    const json* s2 = nullptr;
    for (const auto& su : tr["tree"]["setups"])
        if (su.value("id", std::string()) == sid2) { s2 = &su; break; }
    REQUIRE(s2 != nullptr);
    CHECK((*s2)["stock"]["type"] == "from_solid");
    REQUIRE((*s2)["stock"].contains("solid"));
    CHECK((*s2)["stock"]["solid"]["verts"].size() > 0);
    CHECK((*s2)["stock"]["solid"]["tris"].size() > 0);
    cam_close(doc);
}

TEST_CASE("session: removing a setup drops its simulated stock") {
    const std::string doc = cam_new(json{{"name", "Removed"}})["doc_id"];
    const json setup{{"id", "s1"}, {"name", "S1"}, {"machine", {{"kind", "mill3"}}},
                     {"stock", {{"type", "box"}, {"min", {-10, -10, -5}}, {"max", {10, 10, 0}}}}};
    const json add{{"op", "add_setup"}, {"setup", setup}};
    const json rest{{"op", "set_stock"}, {"setup_id", "s1"},
                    {"stock", {{"type", "from_sim"}, {"setup_id", "s1"}}}};
    cam_apply_ops(doc, -1, json::array({add}));
    cam_simulate(doc, json{{"setup_id", "s1"}});
    // An ordinary edit keeps the remaining stock: rest machining edits the job after simulating.
    cam_apply_ops(doc, -1, json::array({json{{"op", "set_job"}, {"name", "Edited"}}}));
    CHECK_NOTHROW(cam_apply_ops(doc, -1, json::array({rest})));
    cam_apply_ops(doc, -1, json::array({json{{"op", "remove_setup"}, {"setup_id", "s1"}}, add}));
    CHECK_THROWS_AS(cam_apply_ops(doc, -1, json::array({rest})), OpError);
    cam_close(doc);
}

TEST_CASE("undo stack: oldest steps go past the count or byte limit, recent ones stay") {
    const auto trimmed = [](std::size_t steps, std::size_t each, std::size_t max_bytes) {
        std::vector<std::size_t> stack;
        for (std::size_t i = 0; i < steps; ++i) stack.push_back(i);
        chudware::doc::trim_undo_stack(stack, 50, max_bytes, 10,
                                       [&](std::size_t) { return each; });
        return stack;
    };
    CHECK(trimmed(50, 1, 1000).size() == 50);
    CHECK(trimmed(51, 1, 1000).front() == 1);
    CHECK(trimmed(40, 100, 2000).size() == 20);
    CHECK(trimmed(40, 100, 2000).back() == 39);
    CHECK(trimmed(40, 100000, 2000).size() == 10);
    CHECK(trimmed(3, 100000, 2000).size() == 3);
}

TEST_CASE("session: set_stock from_sim before any sim errors (wave 5)") {
    json nw = cam_new(json{{"name", "NoSimYet"}, {"post", "grbl"}});
    std::string doc = nw["doc_id"].get<std::string>();
    json setup = json{{"name", "S1"}, {"machine", json{{"kind", "mill3"}}},
                      {"stock", json{{"type", "box"}, {"min", {-10, -10, -5}}, {"max", {10, 10, 0}}}}};
    json a = cam_apply_ops(doc, -1, json::array({
        json{{"op", "add_setup"}, {"ref", "S"}, {"setup", setup}}}));
    std::string sid = a["id_map"]["S"].get<std::string>();
    bool threw = false;
    std::string msg;
    try {
        cam_apply_ops(doc, a["revision"].get<long>(), json::array({
            json{{"op", "set_stock"}, {"setup_id", sid},
                 {"stock", json{{"type", "from_sim"}, {"setup_id", sid}}}}}));
    } catch (const OpError& e) {
        threw = true;
        msg = e.what();
    }
    CHECK(threw);
    CHECK(msg == "no simulation remaining stock for setup " + sid +
                     " — run cam_simulate first");
    cam_close(doc);
}

TEST_CASE("post: tool re-change warning when T1 ops are separated (wave 5)") {
    Built b = build_mill_job();
    // T1 contour, T2 drill, T1 contour again → T1 appears in 2 separated groups.
    Operation c2 = b.setup.operations[0];
    c2.id = "c2";
    c2.name = "Profile2";
    b.setup.operations.push_back(c2);
    {
        OpContext ctx;
        ctx.machine = b.setup.machine;
        ctx.stock = b.setup.stock;
        ctx.wcs = b.setup.wcs;
        ctx.material_id = "aluminum";
        ctx.tool = *b.tools.find(c2.tool_number);
        b.tps.push_back(generate(c2, ctx).path);
    }
    PostResult r = post_setup(b.setup, b.tools, "grbl", b.tps);
    REQUIRE(r.ok);
    bool found = false;
    for (const auto& w : r.warnings) {
        if (w.find("reorder to save") != std::string::npos &&
            w.find("T1") != std::string::npos) {
            found = true;
            CHECK(w.find("2 separated op groups") != std::string::npos);
            CHECK(w.find("1 tool change") != std::string::npos);
        }
    }
    CHECK(found);
}

TEST_CASE("CAM lifecycle dirty count follows save edit undo redo and close") {
    std::uint64_t before = 0, count = 0;
    REQUIRE(dirty_document_count(before));
    const auto id = cam_new(nlohmann::json{{"name", "Activity"}})["doc_id"].get<std::string>();
    const auto path = std::filesystem::temp_directory_path() / (id + "-activity.cam+");
    struct RemoveFile {
        std::filesystem::path path;
        ~RemoveFile() { std::error_code ec; std::filesystem::remove(path, ec); }
    } remove{path};
    REQUIRE(dirty_document_count(count));
    CHECK(count == before + 1);
    cam_save(id, path.string());
    count = 0; REQUIRE(dirty_document_count(count)); CHECK(count == before);
    cam_apply_ops(id, -1, nlohmann::json::array());
    count = 0; REQUIRE(dirty_document_count(count)); CHECK(count == before + 1);
    cam_save(id, path.string());
    cam_undo(id);
    count = 0; REQUIRE(dirty_document_count(count)); CHECK(count == before + 1);
    cam_save(id, path.string());
    cam_redo(id);
    count = 0; REQUIRE(dirty_document_count(count)); CHECK(count == before + 1);
    REQUIRE(cam_close(id));
    count = 0; REQUIRE(dirty_document_count(count)); CHECK(count == before);
    const auto opened = cam_open(path.string())["doc_id"].get<std::string>();
    count = 0; REQUIRE(dirty_document_count(count)); CHECK(count == before);
    REQUIRE(cam_close(opened));
}

TEST_CASE("CAM lifecycle retains an applied edit when a later batch op refuses") {
    std::uint64_t before = 0, count = 0;
    REQUIRE(dirty_document_count(before));
    const auto id = cam_new(nlohmann::json{{"name", "Before"}})["doc_id"].get<std::string>();
    const auto path = std::filesystem::temp_directory_path() / (id + "-partial-activity.cam+");
    struct RemoveFile {
        std::filesystem::path path;
        ~RemoveFile() { std::error_code ec; std::filesystem::remove(path, ec); }
    } remove{path};
    cam_save(id, path.string());
    CHECK_THROWS(cam_apply_ops(id, -1, nlohmann::json::array({
        {{"op", "set_job"}, {"name", "Unsaved edit"}},
        {{"op", "not_a_cam_operation"}},
    })));
    CHECK(cam_tree(id)["tree"]["name"] == "Unsaved edit");
    REQUIRE(dirty_document_count(count));
    CHECK(count == before + 1);
    REQUIRE(cam_close(id));
}

// ───────────────────────────────────────────────────────────── 4/5-axis ──
#include "cam/audit.h"
#include "cam/kinematics.h"

namespace {
Machine trunnion_ac(bool tcp = true) {
    Machine m;
    m.kind = MachineKind::Mill5;
    m.name = "test trunnion";
    m.kinematics.type = KinematicsType::TableTable;
    m.kinematics.primary = RotaryAxis{"A", {1, 0, 0}, {0, 0, 0}, -120, 120, false};
    m.kinematics.secondary = RotaryAxis{"C", {0, 0, 1}, {0, 0, 0}, -360, 360, true};
    m.kinematics.tcp = tcp;
    return m;
}
Vec3 unit(double x, double y, double z) { return normalized({x, y, z}); }
double dist3(const Vec3& a, const Vec3& b) { return std::hypot(std::hypot(a.x - b.x, a.y - b.y), a.z - b.z); }
double dot3(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// closed cylinder of radius r about the X axis from x0 to x1
TriMesh cylinder_x(double r, double x0, double x1, int n = 72) {
    TriMesh m;
    for (int i = 0; i < n; ++i) {
        const double t = 2 * M_PI * i / n;
        m.verts.push_back({x0, r * std::sin(t), r * std::cos(t)});
        m.verts.push_back({x1, r * std::sin(t), r * std::cos(t)});
    }
    for (int i = 0; i < n; ++i) {
        const int a = 2 * i, b = 2 * ((i + 1) % n);
        m.tris.push_back({a, b, a + 1});
        m.tris.push_back({b, b + 1, a + 1});
    }
    return m;
}
// UV sphere
TriMesh sphere(const Vec3& c, double r, int nu = 48, int nv = 24) {
    TriMesh m;
    for (int j = 0; j <= nv; ++j)
        for (int i = 0; i < nu; ++i) {
            const double v = M_PI * j / nv, u = 2 * M_PI * i / nu;
            m.verts.push_back({c.x + r * std::sin(v) * std::cos(u), c.y + r * std::sin(v) * std::sin(u),
                               c.z + r * std::cos(v)});
        }
    for (int j = 0; j < nv; ++j)
        for (int i = 0; i < nu; ++i) {
            const int a = j * nu + i, b = j * nu + (i + 1) % nu, c2 = a + nu, d = b + nu;
            m.tris.push_back({a, c2, b});
            m.tris.push_back({b, c2, d});
        }
    return m;
}
OpContext multi_ctx(const Machine& m, ToolType type = ToolType::EndmillFlat, double dia = 6) {
    OpContext ctx;
    ctx.machine = m;
    ctx.tool.number = 1;
    ctx.tool.type = type;
    ctx.tool.diameter = dia;
    ctx.tool.corner_radius = type == ToolType::EndmillBall ? dia / 2 : 0;
    ctx.tool.flute_length = 25;
    ctx.tool.shoulder_length = 30;
    ctx.tool.shank_diameter = dia;
    ctx.tool.holder_diameter = 30;
    ctx.tool.holder_length = 40;
    ctx.stock.type = StockType::Box;
    ctx.stock.min = {-30, -30, -20};
    ctx.stock.max = {30, 30, 0};
    return ctx;
}
bool any_tilted(const Toolpath& tp) {
    for (const Move& m : tp.moves) if (!axis_is_vertical(m.axis)) return true;
    return false;
}
}  // namespace

TEST_CASE("kinematics: every layout reproduces the tool axis and tip") {
    const std::vector<Vec3> axes{unit(0, 0, 1), unit(1, 0, 1), unit(0, -1, 1), unit(-1, 1, 0.3),
                                 unit(0.2, 0.9, 0.1), unit(-0.5, -0.5, 0.7)};
    const Vec3 tip{12, -7, 4};
    Kinematics tt = trunnion_ac().kinematics;
    tt.primary.point = {0, 0, -50};      // A centre below program zero
    tt.secondary.point = {3, -2, 0};     // C off-centre
    Kinematics hh;
    hh.type = KinematicsType::HeadHead;
    hh.primary = RotaryAxis{"C", {0, 0, 1}, {0, 0, 150}, -360, 360, true};
    hh.secondary = RotaryAxis{"B", {0, 1, 0}, {0, 0, 150}, -110, 110, false};
    Kinematics ht;
    ht.type = KinematicsType::HeadTable;
    ht.primary = RotaryAxis{"B", {0, 1, 0}, {0, 0, 200}, -100, 100, false};
    ht.secondary = RotaryAxis{"C", {0, 0, 1}, {0, 0, 0}, -360, 360, true};
    for (const Kinematics* k : {&tt, &hh, &ht})
        for (const Vec3& a : axes)
            for (bool tcp : {true, false}) {
                CAPTURE(to_string(k->type));
                CAPTURE(a.x); CAPTURE(a.y); CAPTURE(a.z);
                IkResult ik = inverse_kinematics(*k, tip, a, nullptr, tcp, 90);
                REQUIRE(ik.ok);
                Vec3 t2, a2;
                forward_kinematics(*k, ik.joints, tcp, 90, t2, a2);
                CHECK(dot3(a2, a) == doctest::Approx(1).epsilon(1e-9));
                CHECK(dist3(t2, tip) < 1e-7);
            }
}

TEST_CASE("kinematics: singular C keeps the previous angle; limits refuse") {
    const Kinematics k = trunnion_ac().kinematics;
    Joints prev;
    prev.a1 = -30;
    prev.a2 = 77;
    IkResult v = inverse_kinematics(k, {0, 0, 0}, {0, 0, 1}, &prev, true);
    REQUIRE(v.ok);
    CHECK(v.singular);
    CHECK(v.joints.a1 == doctest::Approx(0));
    CHECK(v.joints.a2 == doctest::Approx(77));
    // continuous C unwinds next to the previous angle instead of jumping back
    prev = {{0, 0, 0}, -45, 350};
    IkResult w = inverse_kinematics(k, {0, 0, 0}, unit(0.1, 0.05, 1), &prev, true);
    REQUIRE(w.ok);
    CHECK(std::fabs(w.joints.a2 - 350) < 180);
    // A is limited to [-120, 120]; an axis pointing down needs 180
    IkResult down = inverse_kinematics(k, {0, 0, 0}, {0, 0, -1}, nullptr, true);
    CHECK_FALSE(down.ok);
    // one A rotary cannot tilt the tool about Y
    Machine m4;
    m4.kind = MachineKind::Mill4;
    const Kinematics k4 = effective_kinematics(m4);
    REQUIRE(has_rotary(k4));
    CHECK_FALSE(is_five_axis(k4));
    CHECK(inverse_kinematics(k4, {0, 0, 0}, unit(0, 1, 1), nullptr, true).ok);
    CHECK_FALSE(inverse_kinematics(k4, {0, 0, 0}, unit(1, 0, 1), nullptr, true).ok);
}

TEST_CASE("model: kinematics and tool axes round-trip through JSON") {
    const Machine m = trunnion_ac();
    const Machine back = Machine::from_json(json::parse(m.to_json().dump()));
    CHECK(back.kinematics.type == KinematicsType::TableTable);
    CHECK(back.kinematics.secondary.letter == "C");
    CHECK(back.kinematics.secondary.continuous);
    CHECK(back.kinematics.primary.min_deg == doctest::Approx(-120));
    CHECK(back.kinematics.tcp);
    Move mv;
    CHECK_FALSE(mv.to_json().contains("axis"));
    mv.axis = unit(0, 1, 1);
    CHECK(Move::from_json(mv.to_json()).axis.y == doctest::Approx(std::sqrt(0.5)));
    CHECK(op_type_from_string("swarf") == OpType::Swarf);
    CHECK(op_type_from_string("multiaxis_finish") == OpType::MultiAxisFinish);
}

TEST_CASE("3+2: a pocket on a tilted work plane is cut along the plane normal") {
    Operation op;
    op.id = "side_pocket";
    op.type = OpType::Pocket2D;
    op.stepdown = 2;
    op.heights.top = 0;
    op.heights.bottom = -4;
    op.heights.clearance = 10;
    op.heights.retract = 3;
    op.geometry["regions"] = json::array({to_json(square(0, 0, 8))});
    WCS w;
    w.origin = {0, -30, -10};        // the -Y face of the stock
    w.z_dir = {0, -1, 0};
    w.x_dir = {1, 0, 0};
    op.wcs = w;
    GenResult r = generate(op, multi_ctx(trunnion_ac()));
    REQUIRE_MESSAGE(r.ok, r.error);
    double ymin = 1e9, ymax = -1e9;
    for (const Move& m : r.path.moves) {
        CHECK(dot3(m.axis, {0, -1, 0}) == doctest::Approx(1));
        if (m.kind == MoveKind::Cut || m.kind == MoveKind::Arc) {
            ymin = std::min(ymin, m.to.y);
            ymax = std::max(ymax, m.to.y);
            CHECK(std::fabs(m.to.z + 10) <= 8 + 1e-6);   // inside the face's square
        }
    }
    CHECK(ymin >= -30 - 1e-6);                             // never outside the face
    CHECK(ymax == doctest::Approx(-26).epsilon(1e-6));   // floor 4 mm into it
    // a 3-axis machine refuses instead of cutting along the wrong axis
    GenResult flat = generate(op, multi_ctx(Machine{}));
    CHECK_FALSE(flat.ok);
    CHECK(has(flat.error, "4- or 5-axis"));
}

TEST_CASE("5-axis drilling: each hole is drilled along its own axis") {
    Operation op;
    op.id = "angled_holes";
    op.type = OpType::Drill;
    op.cycle = "peck";
    op.peck = 3;
    op.heights.top = 0;
    op.heights.bottom = -10;
    op.heights.retract = 2;
    op.heights.clearance = 15;
    op.geometry["points"] = json::array({to_json(Vec3{10, 0, 0}), to_json(Vec3{-10, 0, 0})});
    op.geometry["axes"] = json::array({to_json(unit(1, 0, 1)), to_json(unit(0, 1, 1))});
    GenResult r = generate(op, multi_ctx(trunnion_ac(), ToolType::Drill, 5));
    REQUIRE_MESSAGE(r.ok, r.error);
    // the deepest point of each hole lies 10 mm down its axis
    bool hole1 = false, hole2 = false;
    for (const Move& m : r.path.moves) {
        if (dist3(m.to, {10 - 10 * std::sqrt(0.5), 0, -10 * std::sqrt(0.5)}) < 1e-6) hole1 = true;
        if (dist3(m.to, {-10, -10 * std::sqrt(0.5), -10 * std::sqrt(0.5)}) < 1e-6) hole2 = true;
    }
    CHECK(hole1);
    CHECK(hole2);
    GenResult flat = generate(op, multi_ctx(Machine{}, ToolType::Drill, 5));
    CHECK_FALSE(flat.ok);
}

TEST_CASE("rotary wrap: a line drawn on the unrolled cylinder wraps around it") {
    Machine m4;
    m4.kind = MachineKind::Mill4;
    Operation op;
    op.id = "wrap";
    op.type = OpType::RotaryWrap;
    op.heights.top = 0;
    op.heights.bottom = -1;
    op.heights.clearance = 5;
    op.heights.retract = 2;
    op.extra["wrap_radius"] = 20.0;
    // a quarter turn around the cylinder at x = 5
    op.geometry["contours"] = json::array({json::array({json::array({5, 0}), json::array({5, M_PI * 10})})});
    GenResult r = generate(op, multi_ctx(m4, ToolType::EndmillFlat, 2));
    REQUIRE_MESSAGE(r.ok, r.error);
    double last_th = -1;
    for (const Move& m : r.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        CHECK(std::hypot(m.to.y, m.to.z) == doctest::Approx(19));      // 1 mm deep
        CHECK(m.to.x == doctest::Approx(5));
        CHECK(dot3(m.axis, normalized({0, m.to.y, m.to.z})) == doctest::Approx(1));
        last_th = std::atan2(m.to.y, m.to.z);
    }
    CHECK(last_th == doctest::Approx(M_PI / 2));
}

TEST_CASE("rotary 4-axis: a cylinder is finished at its radius from every angle") {
    Machine m4;
    m4.kind = MachineKind::Mill4;
    Operation op;
    op.id = "rot4";
    op.type = OpType::Rotary4;
    op.stepover = 4;
    op.geometry["mesh"] = to_json(cylinder_x(15, -20, 20, 120));
    OpContext ctx = multi_ctx(m4, ToolType::EndmillBall, 6);
    GenResult r = generate(op, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    int cuts = 0;
    for (const Move& m : r.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        const double rr = std::hypot(m.to.y, m.to.z);
        if (std::fabs(m.to.x) < 15 && rr < 16) {
            CHECK(rr == doctest::Approx(15).epsilon(0.004));   // never inside the part
            CHECK(rr >= 15 - 1e-6 - 15 * (1 - std::cos(M_PI / 120)));
            ++cuts;
        }
    }
    CHECK(cuts > 100);
    // roughing steps down from the stock radius
    op.extra["strategy"] = "rough";
    op.extra["stock_radius"] = 22.0;
    op.stepdown = 3;
    GenResult rough = generate(op, ctx);
    REQUIRE(rough.ok);
    CHECK(rough.path.moves.size() > r.path.moves.size());
}

TEST_CASE("swarf: the tool flank rides a slanted wall on the chosen side") {
    Operation op;
    op.id = "flank";
    op.type = OpType::Swarf;
    op.comp_side = CompSide::Left;
    op.heights.clearance = 30;
    // a wall along +X leaning 30 degrees toward -Y
    const double lean = std::tan(M_PI / 6) * 10;
    op.geometry["rails"] = json::array({json{{"bottom", json::array({json::array({0, 0, -10}), json::array({40, 0, -10})})},
                                             {"top", json::array({json::array({0, -lean, 0}), json::array({40, -lean, 0})})}}});
    OpContext ctx = multi_ctx(trunnion_ac(), ToolType::EndmillFlat, 8);
    GenResult r = generate(op, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    const Vec3 ruling = unit(0, -lean, 10);
    bool cut = false;
    for (const Move& m : r.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        cut = true;
        CHECK(dot3(m.axis, ruling) == doctest::Approx(1));
        // the tip is one radius off the wall's foot, on its left (+Y of travel along +X),
        // square to the leaning wall
        CHECK(m.to.y == doctest::Approx(4 * std::cos(M_PI / 6)));
        CHECK(m.to.z == doctest::Approx(-10 + 4 * std::sin(M_PI / 6)));
    }
    CHECK(cut);
    op.comp_side = CompSide::On;
    CHECK_FALSE(generate(op, ctx).ok);
    CHECK_FALSE(generate(op, multi_ctx(Machine{})).ok);
}

TEST_CASE("multi-axis finish: a ball mill follows a dome with the axis on its normal") {
    Operation op;
    op.id = "dome";
    op.type = OpType::MultiAxisFinish;
    op.stepover = 3;
    op.heights.clearance = 40;
    const Vec3 c{0, 0, -10};
    op.geometry["mesh"] = to_json(sphere(c, 20, 96, 48));
    op.extra["max_tilt_deg"] = 60.0;
    OpContext ctx = multi_ctx(trunnion_ac(), ToolType::EndmillBall, 6);
    GenResult r = generate(op, ctx);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(any_tilted(r.path));
    int cuts = 0;
    for (const Move& m : r.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        ++cuts;
        // ball centre = tip + R*axis sits R off the sphere (facet error allowed)
        const Vec3 ctr{m.to.x + 3 * m.axis.x, m.to.y + 3 * m.axis.y, m.to.z + 3 * m.axis.z};
        CHECK(dist3(ctr, c) == doctest::Approx(23).epsilon(0.01));
        CHECK(std::acos(std::min(1.0, m.axis.z)) <= M_PI / 3 + 1e-6);
    }
    CHECK(cuts > 50);
    // a flat end mill's contact would move with the axis: refused
    CHECK_FALSE(generate(op, multi_ctx(trunnion_ac(), ToolType::EndmillFlat, 6)).ok);
}

TEST_CASE("post: 5-axis output in TCP, joint and 3+2 work-plane modes") {
    Job job;
    Tool t;
    t.number = 1;
    t.type = ToolType::EndmillFlat;
    t.diameter = 8;
    t.overall_length = 80;
    job.tools.tools.push_back(t);
    Setup su;
    su.machine = trunnion_ac();
    su.stock.type = StockType::Box;
    su.stock.min = {-30, -30, -20};
    su.stock.max = {30, 30, 0};
    Operation op;
    op.id = "flank";
    op.type = OpType::Swarf;
    op.comp_side = CompSide::Left;
    op.rpm = 8000;
    op.feed = 600;
    op.heights.clearance = 30;
    op.geometry["rails"] = json::array({json{{"bottom", json::array({json::array({-20, -20, -10}), json::array({20, -20, -10}), json::array({20, 20, -10})})},
                                             {"top", json::array({json::array({-20, -25, 0}), json::array({25, -25, 0}), json::array({25, 20, 0})})}}});
    su.operations.push_back(op);
    OpContext ctx = multi_ctx(su.machine, ToolType::EndmillFlat, 8);
    ctx.tool = t;
    GenResult g = generate(op, ctx);
    REQUIRE_MESSAGE(g.ok, g.error);
    job.setups.push_back(su);

    // Fanuc: TCP on, tip coordinates and A/C words; the audit maps it back cleanly
    PostResult fan = post_setup(su, job.tools, "fanuc", {g.path});
    REQUIRE_MESSAGE(fan.ok, fan.error);
    CHECK(has(fan.gcode, "G43.4 H1"));
    CHECK(has(fan.gcode, " A"));
    CHECK(has(fan.gcode, " C"));
    CHECK(has(fan.gcode, "G28"));          // lifted clear before the rotaries turn
    json aud = audit_program(job, fan.gcode, "fanuc", su.machine, {g.path}, "cam_post");
    CHECK_MESSAGE(aud["errors"].empty(), aud.dump());

    // LinuxCNC has no TCP: joint positions and inverse-time feed
    PostResult lcnc = post_setup(su, job.tools, "linuxcnc", {g.path});
    REQUIRE_MESSAGE(lcnc.ok, lcnc.error);
    CHECK(has(lcnc.gcode, "G93"));
    CHECK_FALSE(has(lcnc.gcode, "G43.4"));
    json aud2 = audit_program(job, lcnc.gcode, "linuxcnc", su.machine, {g.path}, "cam_post");
    CHECK_MESSAGE(aud2["errors"].empty(), aud2.dump());

    // GRBL has no rotary output; a 3-axis machine cannot tilt at all
    CHECK_FALSE(post_setup(su, job.tools, "grbl", {g.path}).ok);
    Setup flat = su;
    flat.machine = Machine{};
    CHECK_FALSE(post_setup(flat, job.tools, "fanuc", {g.path}).ok);

    // 3+2: a fixed tilted plane posts through G68.2 / G53.1 on Fanuc
    Operation side;
    side.id = "side";
    side.type = OpType::Contour2D;
    side.rpm = 8000;
    side.feed = 600;
    side.heights.top = 0;
    side.heights.bottom = -2;
    side.heights.clearance = 10;
    side.heights.retract = 3;
    side.geometry["contours"] = json::array({to_json(square(0, 0, 6).outer)});
    WCS w;
    w.origin = {0, -30, -10};
    w.z_dir = {0, -1, 0};
    side.wcs = w;
    Setup su2 = su;
    su2.operations = {side};
    GenResult gs = generate(side, ctx);
    REQUIRE_MESSAGE(gs.ok, gs.error);
    PostResult plane = post_setup(su2, job.tools, "fanuc", {gs.path});
    REQUIRE_MESSAGE(plane.ok, plane.error);
    CHECK(has(plane.gcode, "G68.2 X0.000 Y-30.000 Z-10.000"));
    CHECK(has(plane.gcode, "G53.1"));
    CHECK(has(plane.gcode, "G69"));
    Job job2 = job;
    job2.setups = {su2};
    json aud3 = audit_program(job2, plane.gcode, "fanuc", su2.machine, {gs.path}, "cam_post");
    CHECK_MESSAGE(aud3["errors"].empty(), aud3.dump());
    // without a work-plane cycle the same op goes out as joint positions
    PostOptions mo;
    mo.multiaxis_mode = "machine";
    PostResult joint = post_setup(su2, job.tools, "fanuc", {gs.path}, mo);
    REQUIRE_MESSAGE(joint.ok, joint.error);
    CHECK_FALSE(has(joint.gcode, "G68.2"));
    CHECK(has(joint.gcode, "A-90.000"));
}

TEST_CASE("simulate: tilted moves remove stock and say how they were modelled") {
    Setup su;
    su.machine = trunnion_ac();
    su.stock.type = StockType::Box;
    su.stock.min = {-30, -30, -20};
    su.stock.max = {30, 30, 0};
    ToolLibrary lib;
    Tool t;
    t.number = 1;
    t.diameter = 6;
    t.flute_length = 20;
    lib.tools.push_back(t);
    Toolpath tp;
    tp.op_id = "tilted";
    tp.tool_number = 1;
    const Vec3 a = unit(0, -1, 1);
    tp.moves.push_back(Move{MoveKind::Rapid, {-20, 0, 10}, false, {}, 0, 8000, 0, a});
    tp.moves.push_back(Move{MoveKind::Plunge, {-20, 0, -3}, false, {}, 300, 0, 0, a});
    tp.moves.push_back(Move{MoveKind::Cut, {20, 0, -3}, false, {}, 600, 0, 0, a});
    tp.moves.push_back(Move{MoveKind::Retract, {20, 0, 10}, false, {}, 0, 0, 0, a});
    SimResult r = simulate_setup(su, lib, {tp}, TriMesh{}, SimOptions{});
    CHECK(r.removed_volume_mm3 > 100);
    bool said = false;
    for (const auto& w : r.warnings) said = said || has(w, "ball-ended capsule");
    CHECK(said);
}

// ── router job regressions (GRBL, 2 mm end mill, 3 mm carbon fibre sheet) ─────────────
namespace {
Region circle_region(double cx, double cy, double r, int n = 96) {
    Region reg;
    for (int i = 0; i < n; ++i) {
        const double a = 2 * M_PI * i / n;
        reg.outer.push_back({cx + r * std::cos(a), cy + r * std::sin(a)});
    }
    return reg;
}
double max_radius_from(const Toolpath& tp, double cx, double cy, double z_below) {
    double m = 0;
    for (const Move& mv : tp.moves)
        if (mv.kind != MoveKind::Rapid && mv.kind != MoveKind::Retract && mv.to.z < z_below)
            m = std::max(m, std::hypot(mv.to.x - cx, mv.to.y - cy));
    return m;
}
std::string op_error_text(const std::function<void()>& f, std::string* code = nullptr) {
    try {
        f();
    } catch (const OpError& e) {
        if (code) *code = e.code;
        return e.what();
    }
    FAIL("expected OpError");
    return {};
}
// A GRBL router job on carbon fibre: a 2 mm tool (and a 3 mm one), one setup, one op.
std::string router_job(const json& op, const std::string& kind = "router", int tools = 1) {
    std::string doc = cam_new(json{{"name", "Plates"}, {"post", "grbl"}})["doc_id"].get<std::string>();
    json setup = json{{"name", "S1"},
                      {"machine", json{{"kind", kind}, {"max_rpm", 24000}, {"rapid_xy", 4000}, {"rapid_z", 1500}}},
                      {"stock", json{{"type", "box"}, {"min", {-40, -40, -3}}, {"max", {40, 40, 0}},
                                     {"material", "carbon_fiber"}}}};
    json ops = json::array({json{{"op", "add_tool"}, {"tool", json{{"number", 1}, {"type", "endmill_flat"},
                                                                   {"diameter", 2}, {"flutes", 2}}}},
                            json{{"op", "add_setup"}, {"ref", "S"}, {"setup", setup}}});
    if (tools > 1)
        ops.push_back(json{{"op", "add_tool"}, {"tool", json{{"number", 2}, {"type", "endmill_flat"},
                                                             {"diameter", 3}, {"flutes", 2}}}});
    json a = cam_apply_ops(doc, -1, ops);
    const std::string sid = a["id_map"]["S"].get<std::string>();
    try {
        cam_apply_ops(doc, -1, json::array({json{{"op", "add_operation"}, {"setup_id", sid}, {"operation", op}}}));
    } catch (...) {
        cam_close(doc);
        throw;
    }
    return doc;
}
json plate_contour(const json& extra = json::object()) {
    json op = json{{"type", "contour2d"}, {"tool_number", 1}, {"comp_side", "outside"},
                   {"direction", "climb"}, {"stepdown", 1.5}, {"tab_count", 0},
                   {"heights", json{{"top", 0}, {"bottom", -3}}},
                   {"geometry", json{{"regions", json::array({to_json(square(0, 0, 10))})}}}};
    op.update(extra);
    return op;
}
}  // namespace

TEST_CASE("feeds: carbon fibre and G10 have routing data and keep chipload under the rpm clamp") {
    const CuttingDB& db = CuttingDB::builtin();
    REQUIRE(db.find("carbon_fiber"));
    REQUIRE(db.find("g10"));
    CHECK(db.find("carbon_fiber")->sfm_mill == doctest::Approx(600));
    CHECK(db.find("g10")->sfm_mill == doctest::Approx(500));
    Tool t; t.type = ToolType::EndmillFlat; t.diameter = 2; t.flutes = 2;
    Operation op; op.type = OpType::Contour2D;
    Machine free_spindle;  free_spindle.max_rpm = 0;
    Machine router;        router.max_rpm = 24000;
    const Feeds a = compute_feeds(free_spindle, t, op, "carbon_fiber");
    const Feeds b = compute_feeds(router, t, op, "carbon_fiber");
    REQUIRE(a.rpm > 24000);  // 600 SFM on 2 mm asks for ~29000 rpm
    CHECK(b.rpm == doctest::Approx(24000));
    // The clamp lowers the feed with the rpm, so the chip per tooth is unchanged (it was
    // 0.006 mm/tooth on the demo job: rubbing, not cutting).
    CHECK(b.feed / (b.rpm * 2) == doctest::Approx(a.feed / (a.rpm * 2)).epsilon(1e-6));
    CHECK(b.feed / (b.rpm * 2) >= 0.015);
    // An unknown material never borrows aluminium's numbers.
    const Feeds u = compute_feeds(router, t, op, "unobtanium");
    CHECK(u.rpm == 0);
    CHECK(u.feed == 0);
}

TEST_CASE("generate: an operation on a material with no cutting data is refused") {
    OpContext ctx = mill_ctx(6.0);
    ctx.material_id = "unobtanium";
    Operation op;
    op.type = OpType::Contour2D;
    op.heights.top = 0; op.heights.bottom = -2;
    op.geometry["regions"] = json::array({to_json(square(0, 0, 10))});
    const GenResult r = generate(op, ctx);
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("unobtanium") != std::string::npos);
    CHECK(r.error.find("carbon_fiber") != std::string::npos);  // lists the valid ids
}

TEST_CASE("contour2d: comp_side outside/inside are honoured, unknown values refused") {
    const std::pair<const char*, double> cases[] = {{"outside", 11.0}, {"left", 11.0}, {"inside", 9.0},
                                                    {"right", 9.0}, {"on", 10.0}};
    for (const auto& [side, half] : cases) {
        CAPTURE(side);
        const std::string doc = router_job(plate_contour(json{{"comp_side", side}, {"lead_in", "none"},
                                                              {"lead_out", "none"}}));
        const json gen = cam_generate(doc, json::object());
        REQUIRE(gen["toolpaths"].size() == 1);
        const Toolpath tp = Toolpath::from_json(gen["toolpaths"][0]);
        double lo = 1e300, hi = -1e300;
        for (const Move& m : tp.moves)
            if (m.kind == MoveKind::Cut) { lo = std::min(lo, m.to.x); hi = std::max(hi, m.to.x); }
        CHECK(hi == doctest::Approx(half).epsilon(1e-3));
        CHECK(lo == doctest::Approx(-half).epsilon(1e-3));
        cam_close(doc);
    }
    std::string code;
    const std::string msg = op_error_text([] { router_job(plate_contour(json{{"comp_side", "outsde"}})); }, &code);
    CHECK(code == "invalid_op");
    CHECK(msg.find("outside") != std::string::npos);
}

TEST_CASE("contour2d: an outside climb profile leads in from the waste side") {
    // Demo bug: comp left (outside) + climb started the lead-in arc 0.48 mm inside the part.
    for (const char* dir : {"climb", "conventional"}) {
        CAPTURE(dir);
        OpContext ctx = mill_ctx(2.0);
        ctx.material_id = "carbon_fiber";
        Operation op = Operation::from_json(json{{"type", "contour2d"}, {"comp_side", "outside"},
                                                 {"direction", dir}, {"stepdown", 1.5},
                                                 {"lead_in", json{{"type", "arc"}, {"radius", 1.5}}},
                                                 {"lead_out", json{{"type", "arc"}, {"radius", 1.5}}},
                                                 {"heights", json{{"top", 0}, {"bottom", -3}}}});
        op.geometry["regions"] = json::array({to_json(square(0, 0, 10))});
        const GenResult r = gen_contour2d(op, ctx);
        REQUIRE(r.ok);
        int leads = 0;
        for (const Move& m : r.path.moves) {
            if (m.kind == MoveKind::Rapid || m.kind == MoveKind::Retract || m.to.z > -1e-9) continue;
            // Tool centre never closer to the 20x20 part than its 1 mm radius.
            const double dx = std::max(std::fabs(m.to.x) - 10.0, 0.0);
            const double dy = std::max(std::fabs(m.to.y) - 10.0, 0.0);
            CHECK(std::hypot(dx, dy) >= 1.0 - 1e-3);
            if (m.kind == MoveKind::Lead) ++leads;
        }
        CHECK(leads > 0);
    }
    // A hole cut inside: its leads stay inside the hole.
    OpContext ctx = mill_ctx(2.0);
    ctx.material_id = "carbon_fiber";
    Region plate = square(0, 0, 20);
    plate.holes.push_back(square(0, 0, 5).outer);
    Operation op = Operation::from_json(json{{"type", "contour2d"}, {"comp_side", "outside"},
                                             {"direction", "climb"},
                                             {"heights", json{{"top", 0}, {"bottom", -1}}}});
    op.geometry["regions"] = json::array({to_json(plate)});
    const GenResult r = gen_contour2d(op, ctx);
    REQUIRE(r.ok);
    for (const Move& m : r.path.moves) {
        if (m.kind == MoveKind::Rapid || m.kind == MoveKind::Retract || m.to.z > -1e-9) continue;
        const double d = std::max(std::fabs(m.to.x), std::fabs(m.to.y));
        const double ox = std::max(std::fabs(m.to.x) - 20.0, 0.0), oy = std::max(std::fabs(m.to.y) - 20.0, 0.0);
        CHECK((d <= 4.0 + 1e-6 || std::hypot(ox, oy) >= 1.0 - 1e-3));  // in the hole, or off the plate
    }
}

TEST_CASE("lead: none, 0, false and a bare radius are accepted; nonsense is refused") {
    CHECK(Lead::from_json("none").type == LeadType::None);
    CHECK(Lead::from_json(0).type == LeadType::None);
    CHECK(Lead::from_json(false).type == LeadType::None);
    CHECK(Lead::from_json(nullptr).type == LeadType::None);
    const Lead l = Lead::from_json(1.5);
    CHECK(l.type == LeadType::Arc);
    CHECK(l.radius == doctest::Approx(1.5));
    CHECK(Lead::from_json(json{{"type", "none"}}).type == LeadType::None);
    CHECK_THROWS_AS(Lead::from_json("spiral"), OpError);
    // Through the session, without a raw json type_error.
    for (const json& v : {json("none"), json(0), json(false)}) {
        const std::string doc = router_job(plate_contour(json{{"lead_in", v}, {"lead_out", v}}));
        const json gen = cam_generate(doc, json::object());
        REQUIRE(gen["toolpaths"].size() == 1);
        CHECK(count_kind(Toolpath::from_json(gen["toolpaths"][0]), MoveKind::Lead) == 0);
        cam_close(doc);
    }
}

TEST_CASE("bore2d: cuts the requested diameter with a helix") {
    OpContext ctx = mill_ctx(2.0);
    ctx.material_id = "carbon_fiber";
    Operation op = Operation::from_json(json{{"type", "bore2d"}, {"stepdown", 1.5},
                                             {"heights", json{{"top", 0}, {"bottom", -3}}}});
    op.extra["diameter"] = 7.0;
    op.geometry["points"] = json::array({json::array({5.0, -4.0, 0.0})});
    GenResult r = gen_bore2d(op, ctx);
    REQUIRE(r.ok);
    // A 7 mm hole with a 2 mm tool: the centre runs at r = 2.5 (it was 1.0, a 4 mm hole).
    CHECK(max_radius_from(r.path, 5, -4, -1e-9) == doctest::Approx(2.5).epsilon(1e-6));
    bool helical = false;
    Vec3 prev{0, 0, 0};
    for (const Move& m : r.path.moves) {
        if (m.kind == MoveKind::Arc && std::fabs(m.to.z - prev.z) > 1e-9) helical = true;
        prev = m.to;
    }
    CHECK(helical);
    CHECK(r.path.bbox_min.z == doctest::Approx(-3));

    // Per-hole diameters from cam_extract(kind="holes").
    Operation holes = op;
    holes.extra = json::object();
    holes.geometry = json{{"holes", json::array({json{{"x", 0}, {"y", 0}, {"dia", 3.2}},
                                                 json{{"x", 20}, {"y", 0}, {"dia", 9.0}}})}};
    r = gen_bore2d(holes, ctx);
    REQUIRE(r.ok);
    double m0 = 0, m20 = 0;
    for (const Move& m : r.path.moves) {
        if (m.kind == MoveKind::Rapid || m.kind == MoveKind::Retract || m.to.z > -1e-9) continue;
        if (m.to.x > 10) m20 = std::max(m20, std::hypot(m.to.x - 20, m.to.y));
        else m0 = std::max(m0, std::hypot(m.to.x, m.to.y));
    }
    CHECK(m0 == doctest::Approx(0.6).epsilon(1e-6));
    CHECK(m20 == doctest::Approx(3.5).epsilon(1e-6));

    // No diameter, or a tool that does not fit: refused, never a tool-sized hole.
    Operation bare = op;
    bare.extra = json::object();
    r = gen_bore2d(bare, ctx);
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("diameter") != std::string::npos);
    Operation small = op;
    small.extra["diameter"] = 1.5;
    r = gen_bore2d(small, ctx);
    CHECK_FALSE(r.ok);
}

TEST_CASE("pocket2d: the helical entry fits the pocket and its diameter is configurable") {
    OpContext ctx = mill_ctx(2.0);
    ctx.material_id = "carbon_fiber";
    Operation op = Operation::from_json(json{{"type", "pocket2d"}, {"stepdown", 1.5},
                                             {"heights", json{{"top", 0}, {"bottom", -3}}}});
    op.geometry["regions"] = json::array({to_json(circle_region(3, 2, 1.1))});
    GenResult r = gen_pocket2d(op, ctx);
    REQUIRE(r.ok);
    // A 2.2 mm hole with a 2 mm tool: nothing may run further than 0.1 mm off centre
    // (the fixed 0.6 mm helix cut it to 3.2 mm).
    CHECK(max_radius_from(r.path, 3, 2, -1e-9) <= 0.1 + 0.01);

    op.ramp.diameter = 6.0;  // fits a 12 mm pocket with a 2 mm tool
    op.geometry["regions"] = json::array({to_json(circle_region(0, 0, 6))});
    r = gen_pocket2d(op, ctx);
    REQUIRE(r.ok);
    bool helix3 = false;
    for (const Move& m : r.path.moves)
        if (m.to.z < -1e-9 && m.to.z > -1.5 + 1e-9 &&
            std::fabs(std::hypot(m.to.x, m.to.y) - 3.0) < 0.05) helix3 = true;
    CHECK(helix3);  // the helix runs on the requested 6 mm diameter

    op.ramp.diameter = 20.0;  // cannot fit: clamped with a warning
    r = gen_pocket2d(op, ctx);
    REQUIRE(r.ok);
    CHECK(max_radius_from(r.path, 0, 0, -1e-9) <= 5.0 + 0.01);
    bool warned = false;
    for (const auto& w : r.warnings) if (w.find("helix diameter") != std::string::npos) warned = true;
    CHECK(warned);
}

TEST_CASE("operations: unknown parameters are refused with the valid names") {
    std::string code;
    std::string msg = op_error_text([] { router_job(plate_contour(json{{"plunge_feed", 100}})); }, &code);
    CHECK(code == "invalid_op");
    CHECK(msg.find("plunge_feed") != std::string::npos);
    CHECK(msg.find("did you mean plunge") != std::string::npos);
    msg = op_error_text([] { router_job(plate_contour(json{{"helix_radius", 1}})); });
    CHECK(msg.find("ramp.diameter") != std::string::npos);
    msg = op_error_text([] { router_job(plate_contour(json{{"ramp", json{{"radius", 1}}}})); });
    CHECK(msg.find("ramp") != std::string::npos);
    // Op-specific names given at the top level are kept (bore2d diameter used to vanish).
    const std::string doc = router_job(json{{"type", "bore2d"}, {"tool_number", 1}, {"diameter", 7},
                                           {"heights", json{{"top", 0}, {"bottom", -3}}},
                                           {"geometry", json{{"points", json::array({json::array({0, 0, 0})})}}}});
    const json tree = cam_tree(doc);
    CHECK(tree["tree"]["setups"][0]["operations"][0]["extra"]["diameter"] == 7);
    const json gen = cam_generate(doc, json::object());
    REQUIRE(gen["toolpaths"].size() == 1);
    CHECK(max_radius_from(Toolpath::from_json(gen["toolpaths"][0]), 0, 0, -1e-9) ==
          doctest::Approx(2.5).epsilon(1e-6));
    // ...and through update_operation, merged into extra.
    const std::string oid = tree["tree"]["setups"][0]["operations"][0]["id"].get<std::string>();
    cam_apply_ops(doc, -1, json::array({json{{"op", "update_operation"}, {"op_id", oid},
                                             {"operation", json{{"diameter", 6}}}}}));
    CHECK(cam_tree(doc)["tree"]["setups"][0]["operations"][0]["extra"]["diameter"] == 6);
    CHECK_THROWS_AS(cam_apply_ops(doc, -1, json::array({json{{"op", "update_operation"}, {"op_id", oid},
                                                             {"operation", json{{"dia", 6}}}}})),
                    OpError);
    cam_close(doc);
    // The schema names them.
    const json types = cam_op_types();
    CHECK(types["common_params"].contains("plunge"));
    CHECK(types["common_params"].contains("comp_side"));
    bool bore_documented = false;
    for (const json& t : types["op_types"])
        if (t["id"] == "bore2d") bore_documented = t["specific_params"].contains("diameter");
    CHECK(bore_documented);
}

TEST_CASE("post: GRBL router program has no coolant, names its tool and waits for the spindle") {
    const json op = plate_contour(json{{"coolant", "flood"}});
    std::string doc = router_job(op);
    json post = cam_post(doc, json::object());
    REQUIRE(post["ok"].get<bool>());
    std::string g = post["gcode"].get<std::string>();
    CHECK(g.find("M8") == std::string::npos);
    CHECK(g.find("M9") == std::string::npos);
    CHECK(g.find("\nT1\n") != std::string::npos);
    const size_t m3 = g.find("M3");
    REQUIRE(m3 != std::string::npos);
    CHECK(g.find("G4 P3", m3) != std::string::npos);
    CHECK(post["tool_changes"].get<int>() == 1);
    bool warned = false;
    for (const auto& w : post["warnings"])
        if (w.get<std::string>().find("coolant") != std::string::npos) warned = true;
    CHECK(warned);
    cam_close(doc);

    // A mill keeps its coolant.
    doc = router_job(op, "mill3");
    g = cam_post(doc, json::object())["gcode"].get<std::string>();
    CHECK(g.find("M8") != std::string::npos);
    CHECK(g.find("M9") != std::string::npos);
    cam_close(doc);

    // Two tools on GRBL: stop and pause for the manual change.
    doc = router_job(op, "router", 2);
    const json tree = cam_tree(doc);
    const std::string sid = tree["tree"]["setups"][0]["id"].get<std::string>();
    const json second = plate_contour(json{{"tool_number", 2}});
    cam_apply_ops(doc, -1, json::array({json{{"op", "add_operation"}, {"setup_id", sid}, {"operation", second}}}));
    post = cam_post(doc, json::object());
    g = post["gcode"].get<std::string>();
    REQUIRE(g.find("\nT2\n") != std::string::npos);
    CHECK(g.find("M0") != std::string::npos);
    CHECK(g.find("M0") < g.find("\nT2\n"));
    CHECK(post["tool_changes"].get<int>() == 2);
    const json a = cam_audit(doc, json::object());
    CHECK(a["stats"]["tool_changes"].get<int>() == 2);
    CHECK(a["stats"]["tools_used"] == json::array({1, 2}));
    cam_close(doc);
}

TEST_CASE("estimate: cam_post, cam_simulate, cam_audit and the setup sheet agree") {
    const std::string doc = router_job(plate_contour(json{{"lead_in", json{{"type", "arc"}, {"radius", 1}}}}));
    const json post = cam_post(doc, json::object());
    REQUIRE(post["ok"].get<bool>());
    const double t_post = post["est_time_s"].get<double>();
    const double t_sim = cam_simulate(doc, json::object())["results"][0]["cycle_time_s"].get<double>();
    const json audit = cam_audit(doc, json::object());
    const double t_audit = audit["stats"]["est_time_s"].get<double>();
    CHECK(t_post > 3.0);  // includes the GRBL spindle dwell
    CHECK(t_sim == doctest::Approx(t_post).epsilon(1e-9));
    CHECK(t_audit == doctest::Approx(t_post).epsilon(1e-9));
    CHECK(audit["stats"]["tools_used"] == json::array({1}));
    CHECK(audit["stats"]["tool_changes"].get<int>() == 1);
    // The audit's own parse of the posted program (arcs by sweep) lands close too.
    const json supplied = cam_audit(doc, json{{"gcode", post["gcode"]}});
    CHECK(supplied["stats"]["est_time_s"].get<double>() == doctest::Approx(t_post).epsilon(0.02));
    // Setup sheet: rpm/feed columns and the same total.
    const json sheet = cam_setup_sheet(doc, json::object());
    const std::string text = sheet["text"].get<std::string>();
    CHECK(text.find("RPM") != std::string::npos);
    CHECK(text.find("24000") != std::string::npos);
    CHECK(sheet["html"].get<std::string>().find("<th>Feed (mm/min)</th>") != std::string::npos);
    const int mm = (int)(t_post / 60), ss = (int)t_post % 60;
    CHECK(text.find("time: " + std::to_string(mm) + "m " + std::to_string(ss) + "s") != std::string::npos);
    cam_close(doc);
}

TEST_CASE("session: a job records the part it machines") {
    json nw = cam_new(json{{"name", "Bound"}, {"part", json{{"doc_id", "doc-part-1"}}}});
    const std::string doc = nw["doc_id"].get<std::string>();
    CHECK(nw["tree"]["part"]["doc_id"] == "doc-part-1");
    cam_apply_ops(doc, -1, json::array({json{{"op", "set_job"}, {"part", json{{"doc_id", "doc-part-2"}}}}}));
    CHECK(cam_tree(doc)["tree"]["part"]["doc_id"] == "doc-part-2");
    const auto path = std::filesystem::temp_directory_path() / "chudware_test_bound.cam+";
    cam_save(doc, path.string());
    const json opened = cam_open(path.string());
    CHECK(opened["tree"]["part"]["doc_id"] == "doc-part-2");
    cam_close(opened["doc_id"].get<std::string>());
    cam_close(doc);
    std::filesystem::remove(path);
}

TEST_CASE("contour2d says which holes the tool does not fit into") {
    OpContext ctx;
    ctx.machine.kind = MachineKind::Mill3;
    ctx.tool.number = 1;
    ctx.tool.diameter = 6;
    Operation op;
    op.type = OpType::Contour2D;
    op.comp_side = CompSide::Left;
    op.heights.top = 0;
    op.heights.bottom = -2;
    auto square = [](double x, double y, double half) {
        return Path2{{x - half, y - half}, {x + half, y - half}, {x + half, y + half}, {x - half, y + half}};
    };
    Region plate{square(0, 0, 40), {square(-20, 0, 2.5), square(20, 0, 2.5), square(0, 20, 6)}};
    op.geometry["regions"] = json::array({to_json(plate)});
    GenResult r = gen_contour2d(op, ctx);
    REQUIRE(r.ok);
    REQUIRE(r.warnings.size() == 1);
    CHECK(r.warnings[0].find("2 holes are too small") != std::string::npos);
    plate.holes.erase(plate.holes.begin(), plate.holes.begin() + 2);
    op.geometry["regions"] = json::array({to_json(plate)});
    CHECK(gen_contour2d(op, ctx).warnings.empty());
}
