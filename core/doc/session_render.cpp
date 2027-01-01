// View rendering and thickness studies. See session.h for the public interface.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_analysis_internal.h"

#include "doc/drawing_session.h"
#include "doc/export2d.h"
#include "doc/recon.h"
#include "geom/aicm.h"
#include "geom/airfoil.h"
#include "geom/booleans.h"
#include "geom/dress.h"
#include "geom/wall_thickness.h"
#include "harness/geometry.h"
#include "util/resource_governor.h"
#include "util/sha256.h"
#include "util/thread_pool.h"

#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <Standard_Failure.hxx>
#include <TopAbs.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS_Shape.hxx>
#include <miniz.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace chudware::doc {

using nlohmann::json;
using namespace session_detail;

// ----------------------------------------------------------------- preview render (vision)
// A tiny OCCT-free software rasterizer: project the tessellated solids isometrically, z-buffer
// + Lambert shade, and PNG-encode. Good enough for the agent to SEE its own model and catch
// gross mistakes (missing features, wrong proportions). Not a pretty renderer.
namespace {
void png_put_u32_be(std::string& out, uint32_t v) {
    out.push_back((char)((v >> 24) & 0xFF));
    out.push_back((char)((v >> 16) & 0xFF));
    out.push_back((char)((v >> 8) & 0xFF));
    out.push_back((char)(v & 0xFF));
}
void png_chunk_rgb(std::string& out, const char tag[4], const std::string& data) {
    png_put_u32_be(out, (uint32_t)data.size());
    std::string body(tag, 4);
    body += data;
    out.append(body);
    mz_ulong crc = mz_crc32(MZ_CRC32_INIT, (const unsigned char*)body.data(), body.size());
    png_put_u32_be(out, (uint32_t)crc);
}
std::string encode_png_rgb(int w, int h, const std::vector<unsigned char>& rgb) {
    std::string out;
    out.append("\x89PNG\r\n\x1a\n", 8);
    std::string ihdr;
    png_put_u32_be(ihdr, (uint32_t)w);
    png_put_u32_be(ihdr, (uint32_t)h);
    ihdr.push_back(8); ihdr.push_back(2); ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    png_chunk_rgb(out, "IHDR", ihdr);
    std::string raw;
    raw.reserve((size_t)h * (1 + (size_t)w * 3));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);  // filter: none
        raw.append((const char*)&rgb[(size_t)y * w * 3], (size_t)w * 3);
    }
    mz_ulong bound = mz_compressBound((mz_ulong)raw.size());
    std::vector<unsigned char> comp(bound);
    mz_ulong clen = bound;
    if (mz_compress2(comp.data(), &clen, (const unsigned char*)raw.data(),
                     (mz_ulong)raw.size(), 9) != MZ_OK)
        clen = 0;
    png_chunk_rgb(out, "IDAT", std::string((char*)comp.data(), clen));
    png_chunk_rgb(out, "IEND", std::string());
    return out;
}

struct RV3 { double x, y, z; };
inline RV3 rsub(const RV3& a, const RV3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline RV3 rcross(const RV3& a, const RV3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline double rdot(const RV3& a, const RV3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline RV3 rnorm(const RV3& a) {
    double l = std::sqrt(rdot(a, a));
    return l < 1e-12 ? RV3{0, 0, 0} : RV3{a.x / l, a.y / l, a.z / l};
}

// ---- annotation overlay: a tiny bitmap font + 2D draw helpers so the agent vision-review
// render is LABELLED (an orientation gizmo + named-face callouts) and COLOUR-CODED by face
// orientation, instead of a bare grey blob the vision model has to guess at. -------------

// Classic 5x7 glyphs, column-major: glyph[j] is column j, bit i (0=top) lights row i.
// Covers space, + - . : 0-9 A-Z — enough for the gizmo letters, the TOP/FRONT/... callouts,
// dimensions, and feature names (upper-cased before drawing).
const unsigned char* glyph5x7(char ch) {
    static const unsigned char F[][5] = {
        {0x00,0x00,0x00,0x00,0x00},                  // ' '
        {0x08,0x08,0x3E,0x08,0x08},                  // '+'
        {0x08,0x08,0x08,0x08,0x08},                  // '-'
        {0x00,0x60,0x60,0x00,0x00},                  // '.'
        {0x00,0x36,0x36,0x00,0x00},                  // ':'
        {0x02,0x01,0x51,0x09,0x06},                  // '?'
        {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},  // 0 1
        {0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},  // 2 3
        {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},  // 4 5
        {0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},  // 6 7
        {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},  // 8 9
        {0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},  // A B
        {0x3E,0x41,0x41,0x41,0x22},{0x7F,0x41,0x41,0x22,0x1C},  // C D
        {0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},  // E F
        {0x3E,0x41,0x49,0x49,0x7A},{0x7F,0x08,0x08,0x08,0x7F},  // G H
        {0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},  // I J
        {0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},  // K L
        {0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},  // M N
        {0x3E,0x41,0x41,0x41,0x3E},{0x7F,0x09,0x09,0x09,0x06},  // O P
        {0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},  // Q R
        {0x46,0x49,0x49,0x49,0x31},{0x01,0x01,0x7F,0x01,0x01},  // S T
        {0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},  // U V
        {0x7F,0x20,0x18,0x20,0x7F},{0x63,0x14,0x08,0x14,0x63},  // W X
        {0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},  // Y Z
    };
    if (ch == ' ') return F[0];
    if (ch == '+') return F[1];
    if (ch == '-') return F[2];
    if (ch == '.') return F[3];
    if (ch == ':') return F[4];
    if (ch == '?') return F[5];
    if (ch >= '0' && ch <= '9') return F[6 + (ch - '0')];
    if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    if (ch >= 'A' && ch <= 'Z') return F[16 + (ch - 'A')];
    return F[0];
}

inline void put_px(std::vector<unsigned char>& img, int W, int H, int x, int y,
                   unsigned char r, unsigned char g, unsigned char b) {
    if (x < 0 || y < 0 || x >= W || y >= H) return;
    size_t p = (size_t)y * W + x;
    img[p * 3] = r; img[p * 3 + 1] = g; img[p * 3 + 2] = b;
}

// Draw `text` at (x,y) top-left, each pixel scaled `sc`x, with a 1px dark halo so it stays
// readable over any face colour. Returns the x just past the string.
int blit_text(std::vector<unsigned char>& img, int W, int H, int x, int y,
              const std::string& text, int sc, unsigned char r, unsigned char g, unsigned char b) {
    int cx = x;
    for (char ch : text) {
        const unsigned char* gly = glyph5x7(ch);
        for (int col = 0; col < 5; ++col)
            for (int row = 0; row < 7; ++row)
                if (gly[col] & (1u << row))
                    for (int dy = 0; dy < sc; ++dy)
                        for (int dx = 0; dx < sc; ++dx) {
                            int px = cx + col * sc + dx, py = y + row * sc + dy;
                            // halo first (8-neighbour dark), then the glyph colour on top
                            for (int oy = -1; oy <= 1; ++oy)
                                for (int ox = -1; ox <= 1; ++ox)
                                    put_px(img, W, H, px + ox, py + oy, 20, 20, 20);
                        }
        // second pass: the bright glyph over the halo
        for (int col = 0; col < 5; ++col)
            for (int row = 0; row < 7; ++row)
                if (gly[col] & (1u << row))
                    for (int dy = 0; dy < sc; ++dy)
                        for (int dx = 0; dx < sc; ++dx)
                            put_px(img, W, H, cx + col * sc + dx, y + row * sc + dy, r, g, b);
        cx += 6 * sc;  // 5px glyph + 1px space
    }
    return cx;
}

void draw_line(std::vector<unsigned char>& img, int W, int H, int x0, int y0, int x1, int y1,
               unsigned char r, unsigned char g, unsigned char b, int thick = 1) {
    int dx = std::abs(x1 - x0), dy = -std::abs(y1 - y0);
    int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx + dy;
    while (true) {
        for (int oy = 0; oy < thick; ++oy)
            for (int ox = 0; ox < thick; ++ox) put_px(img, W, H, x0 + ox, y0 + oy, r, g, b);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void fill_disc(std::vector<unsigned char>& img, int W, int H, int cx, int cy, int rad,
               unsigned char r, unsigned char g, unsigned char b) {
    for (int y = -rad; y <= rad; ++y)
        for (int x = -rad; x <= rad; ++x)
            if (x * x + y * y <= rad * rad) put_px(img, W, H, cx + x, cy + y, r, g, b);
}

// Map an annotation/dimension string onto the 5x7 font's ASCII subset (A-Z 0-9 + - . : space):
// the engine composes callouts with Unicode glyphs (⌀ × ° ± Ø) that the bitmap font can't
// draw, so translate them to ASCII shorthand (⌀->DIA, ×->X, °->DEG, ±->+-) and drop any
// other non-ASCII byte. Used by the drawing renderer's annotation overlay (Bug N-7).
std::string sanitize_label(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size();) {
        unsigned char c = static_cast<unsigned char>(in[i]);
        if (c < 0x80) { out.push_back(in[i]); ++i; continue; }
        // Multibyte UTF-8: recognise the symbols we care about, else skip the sequence.
        if (c == 0xC3 && i + 1 < in.size()) {
            unsigned char d = static_cast<unsigned char>(in[i + 1]);
            if (d == 0x97) out += "X";              // × multiplication sign
            else if (d == 0x98 || d == 0xB8) out += "DIA ";  // Ø/ø
            i += 2; continue;
        }
        if (c == 0xC2 && i + 1 < in.size()) {
            unsigned char d = static_cast<unsigned char>(in[i + 1]);
            if (d == 0xB0) out += " DEG";           // ° degree
            else if (d == 0xB1) out += "+-";        // ± plus-minus
            i += 2; continue;
        }
        if (c == 0xE2 && i + 2 < in.size()) {
            unsigned char d = static_cast<unsigned char>(in[i + 1]);
            unsigned char e = static_cast<unsigned char>(in[i + 2]);
            // The drafting symbols the engine emits in stacked hole callouts + dims, mapped to
            // readable ASCII shorthand so they don't silently vanish from the PNG (the bitmap
            // font has no glyphs for them). ⌀ diameter, ⌴ counterbore, ⌵ countersink, ↧ depth.
            if (d == 0x8C && e == 0x80) { out += "DIA "; i += 3; continue; }   // ⌀ U+2300
            if (d == 0x8C && e == 0xB4) { out += "CBORE "; i += 3; continue; } // ⌴ U+2334
            if (d == 0x8C && e == 0xB5) { out += "CSK "; i += 3; continue; }   // ⌵ U+2335
            if (d == 0x86 && e == 0xA7) { out += "DEPTH "; i += 3; continue; } // ↧ U+21A7
            // fall through to the generic skip for any other 3-byte sequence
        }
        // Unknown multibyte lead: skip this byte and any continuation bytes.
        ++i;
        while (i < in.size() && (static_cast<unsigned char>(in[i]) & 0xC0) == 0x80) ++i;
    }
    return out;
}

// A face callout the renderer overlays: a world anchor (face centroid) + outward normal (for
// back-face culling) + the label text + its colour.
struct RenderLabel {
    int face_id = 0;
    RV3 anchor;
    RV3 normal;
    std::string text;
    unsigned char col[3];
};

// Tint a lit face colour toward its principal-orientation hue when its normal is strongly
// axis-aligned (a flat principal face); curved / oblique faces are left neutral. Returns true
// and writes the tint when aligned. Hues match the gizmo: X=red, Y=green, Z=blue, with the
// negative side a distinct sibling (front=-Y yellow vs back=+Y green; left=-X orange vs right
// =+X red; top=+Z blue vs bottom=-Z teal).
bool orient_tint(double nx, double ny, double nz, unsigned char out[3]) {
    double ax = std::abs(nx), ay = std::abs(ny), az = std::abs(nz);
    double m = std::max({ax, ay, az});
    if (m < 0.92) return false;  // not flat-on a principal axis -> leave neutral
    // Tie-break matches selectors.cpp side_word (Z, then X, then Y) — not float equality on m.
    if (az >= ax && az >= ay) {
        if (nz > 0) { out[0]=90; out[1]=140; out[2]=225; }   // top +Z blue
        else        { out[0]=70; out[1]=175; out[2]=185; }   // bottom -Z teal
    } else if (ax >= ay && ax >= az) {
        if (nx > 0) { out[0]=220; out[1]=80; out[2]=80; }    // right +X red
        else        { out[0]=225; out[1]=140; out[2]=70; }   // left -X orange
    } else {
        if (ny > 0) { out[0]=95; out[1]=185; out[2]=95; }    // back +Y green
        else        { out[0]=215; out[1]=200; out[2]=70; }  // front -Y yellow
    }
    return true;
}

// ---- view spec resolution (task 03: on-request viewing angles) --------------------------------
// A legacy camera is a single direction `dir` = scene-center -> camera (the existing code's `d`).
// An exact perspective camera retains its full WCS pose and projection parameters; doc_render_view
// passes it through to the same rasterizer instead of auto-fitting the scene.
struct PerspectiveCamera {
    RV3 position{0, 0, 0};
    RV3 target{0, 0, 0};
    RV3 up{0, 0, 1};       // exact request value; basis derivation normalizes a private copy
    RV3 forward{0, 0, -1}; // position -> target
    RV3 right{1, 0, 0};
    RV3 true_up{0, 1, 0};
    double vertical_fov_deg = 0;
    double near_plane = 0;
    double far_plane = 0;
};

struct ResolvedView {
    RV3 dir;
    std::string name;
    std::optional<PerspectiveCamera> camera;
    std::string refusal_code;
    std::string refusal_reason;
};

inline RV3 dir_from_az_el(double az_deg, double el_deg) {
    // az measured from the -Y (front) axis toward +X (right); el above the XY plane toward +Z.
    // az=0,el=0 -> front (0,-1,0); az=90 -> right (1,0,0); el=90 -> top (0,0,1).
    const double k = 3.14159265358979323846 / 180.0;
    double a = az_deg * k, e = el_deg * k;
    return rnorm({std::cos(e) * std::sin(a), -std::cos(e) * std::cos(a), std::sin(e)});
}

// Resolve a view spec to either the legacy direction camera or an exact perspective pose.
// Existing malformed/unknown legacy specs deliberately retain their ISO fallback. Once `camera`
// is present, however, it is authoritative: malformed or degenerate values are named refusals.
ResolvedView resolve_view_spec(const nlohmann::json& v) {
    auto legacy = [](RV3 dir, std::string name) -> ResolvedView {
        return {dir, std::move(name), std::nullopt, std::string(), std::string()};
    };
    auto refuse = [](const char* code, const char* reason) -> ResolvedView {
        return {{0, 0, 0}, "PERSPECTIVE", std::nullopt, code, reason};
    };
    auto named = [&](const std::string& s) -> ResolvedView {
        std::string n;
        for (char c : s) n += (char)std::toupper((unsigned char)c);
        if (n == "FRONT")  return legacy({0, -1, 0}, "FRONT");
        if (n == "BACK")   return legacy({0, 1, 0}, "BACK");
        if (n == "TOP")    return legacy({0, 0, 1}, "TOP");
        if (n == "BOTTOM") return legacy({0, 0, -1}, "BOTTOM");
        if (n == "RIGHT")  return legacy({1, 0, 0}, "RIGHT");
        if (n == "LEFT")   return legacy({-1, 0, 0}, "LEFT");
        return legacy(rnorm({1.0, 1.0, 0.8}), "ISO");  // iso / unknown
    };
    if (v.is_string()) return named(v.get<std::string>());
    if (v.is_object()) {
        const auto camera_it = v.find("camera");
        if (camera_it != v.end()) {
            if (!camera_it->is_object())
                return refuse("camera_invalid", "view.camera must be an object");
            const json& cj = *camera_it;
            if (cj.contains("projection") &&
                (!cj.at("projection").is_string() ||
                 cj.at("projection").get<std::string>() != "perspective"))
                return refuse("camera_projection_unsupported",
                              "view.camera.projection must be perspective");
            auto vec3 = [](const json& value, RV3& out) {
                if (!value.is_array() || value.size() != 3) return false;
                for (int i = 0; i < 3; ++i)
                    if (!value[i].is_number() ||
                        !std::isfinite(value[i].get<double>())) return false;
                out = {value[0].get<double>(), value[1].get<double>(),
                       value[2].get<double>()};
                return true;
            };
            PerspectiveCamera camera;
            if (!cj.contains("position") || !vec3(cj.at("position"), camera.position) ||
                !cj.contains("target") || !vec3(cj.at("target"), camera.target) ||
                !cj.contains("up") || !vec3(cj.at("up"), camera.up))
                return refuse("camera_invalid",
                              "camera position, target, and up must be finite 3-vectors");
            auto stable_unit = [](RV3 value, RV3& out) {
                const double magnitude = std::max(
                    {std::abs(value.x), std::abs(value.y), std::abs(value.z)});
                if (!(magnitude > 0.0) || !std::isfinite(magnitude)) return false;
                value = {value.x / magnitude, value.y / magnitude, value.z / magnitude};
                const double length = std::sqrt(rdot(value, value));
                if (!(length > 0.0) || !std::isfinite(length)) return false;
                out = {value.x / length, value.y / length, value.z / length};
                return true;
            };
            RV3 forward_raw = rsub(camera.target, camera.position);
            if (!std::isfinite(forward_raw.x) || !std::isfinite(forward_raw.y) ||
                !std::isfinite(forward_raw.z)) {
                const double coordinate_scale = std::max(
                    {std::abs(camera.position.x), std::abs(camera.position.y),
                     std::abs(camera.position.z), std::abs(camera.target.x),
                     std::abs(camera.target.y), std::abs(camera.target.z)});
                forward_raw = {
                    camera.target.x / coordinate_scale - camera.position.x / coordinate_scale,
                    camera.target.y / coordinate_scale - camera.position.y / coordinate_scale,
                    camera.target.z / coordinate_scale - camera.position.z / coordinate_scale,
                };
            }
            if (!stable_unit(forward_raw, camera.forward))
                return refuse("camera_zero_direction",
                              "camera position and target must differ");
            RV3 normalized_up;
            if (!stable_unit(camera.up, normalized_up))
                return refuse("camera_up_degenerate", "camera up must be non-zero");
            const RV3 right_raw = rcross(camera.forward, normalized_up);
            if (!stable_unit(right_raw, camera.right))
                return refuse("camera_up_parallel",
                              "camera up must not be parallel to the view direction");
            camera.true_up = rcross(camera.right, camera.forward);
            if (!cj.contains("vertical_fov_deg") ||
                !cj.at("vertical_fov_deg").is_number()) {
                return refuse("camera_fov_invalid",
                              "camera vertical_fov_deg must be in (0, 179)");
            }
            camera.vertical_fov_deg = cj.at("vertical_fov_deg").get<double>();
            const double tan_half_fov = std::tan(
                camera.vertical_fov_deg * 3.14159265358979323846 / 360.0);
            const double min_tan_for_viewport =
                1024.0 / std::numeric_limits<double>::max();
            if (!std::isfinite(camera.vertical_fov_deg) ||
                !(camera.vertical_fov_deg > 0.0 && camera.vertical_fov_deg < 179.0) ||
                !std::isfinite(tan_half_fov) || !(tan_half_fov >= min_tan_for_viewport))
                return refuse("camera_fov_invalid",
                              "camera vertical_fov_deg must yield a finite focal length");
            if (!cj.contains("near") || !cj.at("near").is_number() ||
                !cj.contains("far") || !cj.at("far").is_number())
                return refuse("camera_clip_range_invalid",
                              "camera clipping range must satisfy 0 < near < far");
            camera.near_plane = cj.at("near").get<double>();
            camera.far_plane = cj.at("far").get<double>();
            if (!std::isfinite(camera.near_plane) || !std::isfinite(camera.far_plane) ||
                !(camera.near_plane > 0.0 && camera.near_plane < camera.far_plane))
                return refuse("camera_clip_range_invalid",
                              "camera clipping range must satisfy 0 < near < far");
            const RV3 scene_to_camera{-camera.forward.x, -camera.forward.y, -camera.forward.z};
            ResolvedView out = legacy(scene_to_camera, "PERSPECTIVE");
            out.camera = camera;
            return out;
        }
        if (v.contains("dir") && v.at("dir").is_array() && v.at("dir").size() >= 3) {
            const auto& a = v.at("dir");
            RV3 dir = rnorm({a[0].get<double>(), a[1].get<double>(), a[2].get<double>()});
            if (rdot(dir, dir) > 1e-9)
                return legacy(dir, v.value("name", std::string("VIEW")));
        }
        if (v.contains("azimuth") || v.contains("elevation")) {
            double az = v.value("azimuth", 0.0), el = v.value("elevation", 0.0);
            RV3 dir = dir_from_az_el(az, el);
            std::string nm = "AZ" + std::to_string((long)std::lround(az)) +
                             " EL" + std::to_string((long)std::lround(el));
            return legacy(dir, nm);
        }
        if (v.contains("view") && v.at("view").is_string())
            return named(v.at("view").get<std::string>());
    }
    return legacy(rnorm({1.0, 1.0, 0.8}), "ISO");
}

// ---- explicit close-up framing (feature emphasis) -------------------------------------
// Auto-fit frames the WHOLE model, so a Ø5 hole in a 120 mm plate lands on ~30 px and every
// consumer was forced to crop-and-upscale that patch into mush. `RenderFocus` frames a world
// AABB instead: the rasterizer fits THAT box to the frame, so a close-up is RENDERED at full
// resolution rather than magnified after the fact.
//   margin     — padding as a fraction of the box's projected size (0.15 = 15% each side).
//   clip_near  — drop fragments in FRONT of the box, a deterministic cutaway that lets the
//                camera see into a bore or pocket without a separate section operation.
struct RenderFocus {
    RV3 lo{0, 0, 0}, hi{0, 0, 0};
    double margin = 0.15;
    bool clip_near = false;
};

// The orthographic projection the rasterizer actually used, echoed back so an overlay can
// reproject world points through the EXACT camera instead of re-deriving it and landing a
// pixel (or, on a cropped image, a hundred pixels) off.
struct RenderFrame {
    RV3 center{0, 0, 0}, r{1, 0, 0}, u{0, 1, 0}, d{0, 0, 1};
    double scale = 0, cu = 0, cv = 0;
    int W = 0, H = 0;
    // Camera depth (dot(p - center, d)) of the near-clip plane, +inf when nothing was clipped.
    // An overlay MUST apply the same cut or its depth test disagrees with these pixels: on a
    // cutaway the material the engine removed still wins the overlay's z-test, so the target
    // it was cut to reveal comes back "occluded" and paints nothing.
    double clip_depth = 0;
    bool clipped = false;
    // Inclusive pixel bounds and leader endpoints for subsequent image overlays.
    std::vector<std::array<int, 4>> annotation_rects, annotation_leaders;
    std::map<uint32_t, int> section_hatches;  // viewport body ID -> pattern for this cut
};

// What each pixel of a render shows, for overlays drawn onto it (`view.pixels`).
struct RenderPixels {
    std::vector<double> depth;  // the renderer's depth, larger is nearer; -1e30 is background
    std::vector<int32_t> face;  // over all bodies, as in the display mesh; -1 none, -2 cut face
    std::vector<uint32_t> cap;  // the body of a cut face, else 0; empty without a section
    int32_t faces = 0;
};

// Half-space section: keeps dot(p - point, normal) <= 0 (normal is unit). `ghost` draws the
// removed half as a faint fill + dashed B-rep edges, `hatch` hatches the cap. Shared by
// doc_render_view (`view.section`) and doc_view_metrics (`section` / `sections`).
struct SectionSpec {
    RV3 point{0, 0, 0};
    RV3 normal{0, 0, 1};
    bool ghost = true;
    bool hatch = true;
};

// Parse a section object. Returns 0 for absent/null (no section), 1 when `out` was filled,
// -1 on a malformed spec (reason written) — a bad section is a named refusal, never ignored.
int parse_section_spec(const nlohmann::json& spec, SectionSpec& out, std::string& reason) {
    if (spec.is_null()) return 0;
    if (!spec.is_object()) {
        reason = "section must be an object {point:[x,y,z], normal:[x,y,z]} or null";
        return -1;
    }
    auto vec3 = [](const nlohmann::json& o, const char* key, RV3& v) {
        const auto it = o.find(key);
        if (it == o.end() || !it->is_array() || it->size() != 3) return false;
        for (int i = 0; i < 3; ++i)
            if (!(*it)[i].is_number() || !std::isfinite((*it)[i].get<double>())) return false;
        v = {(*it)[0].get<double>(), (*it)[1].get<double>(), (*it)[2].get<double>()};
        return true;
    };
    SectionSpec s;
    RV3 n{0, 0, 0};
    if (!vec3(spec, "point", s.point) || !vec3(spec, "normal", n)) {
        reason = "section point and normal must be finite 3-vectors";
        return -1;
    }
    const double scale = std::max({std::abs(n.x), std::abs(n.y), std::abs(n.z)});
    if (!(scale > 0.0)) {
        reason = "section normal must be non-zero";
        return -1;
    }
    s.normal = rnorm({n.x / scale, n.y / scale, n.z / scale});
    for (const char* key : {"ghost", "hatch"}) {
        const auto it = spec.find(key);
        if (it == spec.end() || it->is_null()) continue;
        if (!it->is_boolean()) {
            reason = std::string("section.") + key + " must be a boolean";
            return -1;
        }
        (std::string(key) == "ghost" ? s.ghost : s.hatch) = it->get<bool>();
    }
    out = s;
    return 1;
}

nlohmann::json section_spec_json(const SectionSpec& s) {
    return nlohmann::json{{"point", nlohmann::json::array({s.point.x, s.point.y, s.point.z})},
                          {"normal", nlohmann::json::array({s.normal.x, s.normal.y, s.normal.z})},
                          {"ghost", s.ghost},
                          {"hatch", s.hatch}};
}

// The camera the software rasterizer projects through — legacy orthographic auto-fit or an
// exact perspective pose. r/u/depth_axis are orthonormal (depth_axis = forward for a pose, the
// scene->camera `d` for orthographic), so a world point is exactly
// c + pu*r + pv*u + pd*depth_axis; that is what lets a world half-space clip in camera space.
struct ViewProjection {
    bool perspective = false;
    RV3 c{0, 0, 0}, r{1, 0, 0}, u{0, 1, 0}, d{0, 0, 1}, depth_axis{0, 0, 1};
    double scale = 0, cu = 0, cv = 0;
    int W = 0, H = 0;
    double near_plane = 0, far_plane = 0;

    void project(double x, double y, double z, double& pu, double& pv, double& pd) const {
        RV3 p = rsub({x, y, z}, c);
        pu = rdot(p, r);
        pv = rdot(p, u);
        pd = rdot(p, depth_axis);
    }
    void to_screen(double pu, double pv, double pd, double& sx, double& sy) const {
        if (perspective) {
            sx = pu * scale / pd + W / 2.0;
            sy = H / 2.0 - pv * scale / pd;
        } else {
            sx = (pu - cu) * scale + W / 2.0;
            sy = H / 2.0 - (pv - cv) * scale;
        }
    }
};

ViewProjection perspective_view_projection(const PerspectiveCamera& camera, int W, int H) {
    ViewProjection vp;
    vp.perspective = true;
    vp.c = camera.position;
    vp.d = RV3{-camera.forward.x, -camera.forward.y, -camera.forward.z};
    vp.r = camera.right;
    vp.u = camera.true_up;
    vp.depth_axis = camera.forward;
    vp.scale = (H * 0.5) / std::tan(camera.vertical_fov_deg * 3.14159265358979323846 / 360.0);
    vp.W = W;
    vp.H = H;
    vp.near_plane = camera.near_plane;
    vp.far_plane = camera.far_plane;
    return vp;
}

// `lam` is the vertex's diffuse term, carried through clipping so a body that ships
// per-vertex normals shades SMOOTHLY (Gouraud) instead of one flat tone per triangle.
// `rgb` is the vertex's own base colour, read only for per-vertex coloured bodies (a
// scalar field such as wall thickness).
struct ProjectedVertex {
    double pu, pv, pd, lam;
    double rgb[3] = {0.0, 0.0, 0.0};
};

template <class SignedDistance>
void clip_halfspace(const std::vector<ProjectedVertex>& input,
                    std::vector<ProjectedVertex>& output,
                    const SignedDistance& signed_distance) {
    output.clear();
    if (input.empty()) return;
    ProjectedVertex previous = input.back();
    double previous_distance = signed_distance(previous);
    bool previous_inside = previous_distance >= 0.0;
    for (const ProjectedVertex& current : input) {
        const double current_distance = signed_distance(current);
        const bool current_inside = current_distance >= 0.0;
        if (current_inside != previous_inside) {
            const double t = previous_distance /
                             (previous_distance - current_distance);
            ProjectedVertex cut_vertex{
                previous.pu + t * (current.pu - previous.pu),
                previous.pv + t * (current.pv - previous.pv),
                previous.pd + t * (current.pd - previous.pd),
                previous.lam + t * (current.lam - previous.lam),
            };
            for (int c = 0; c < 3; ++c)
                cut_vertex.rgb[c] = previous.rgb[c] + t * (current.rgb[c] - previous.rgb[c]);
            output.push_back(cut_vertex);
        }
        if (current_inside) output.push_back(current);
        previous = current;
        previous_distance = current_distance;
        previous_inside = current_inside;
    }
}

// True when a camera-space vertex lies inside all six planes of a perspective frustum.
inline bool inside_frustum(const ViewProjection& vp, const ProjectedVertex& p) {
    const double tan_y = 0.5 * vp.H / vp.scale;
    const double tan_x = tan_y * vp.W / vp.H;
    return p.pd - vp.near_plane >= 0.0 && vp.far_plane - p.pd >= 0.0 &&
           p.pu + p.pd * tan_x >= 0.0 && p.pd * tan_x - p.pu >= 0.0 &&
           p.pv + p.pd * tan_y >= 0.0 && p.pd * tan_y - p.pv >= 0.0;
}

// Clip a camera-space polygon to the perspective frustum: near, far, then the four side
// planes through the frame edges, so integer raster bounds are formed only from on-frame
// vertices. A polygon wholly inside skips the clipper (which would return it unchanged).
void clip_to_frustum(const ViewProjection& vp, std::vector<ProjectedVertex>& polygon,
                     std::vector<ProjectedVertex>& scratch) {
    bool all_inside = true;
    for (const ProjectedVertex& p : polygon)
        if (!inside_frustum(vp, p)) { all_inside = false; break; }
    if (all_inside) return;
    const double tan_y = 0.5 * vp.H / vp.scale;
    const double tan_x = tan_y * vp.W / vp.H;
    auto clip = [&](const auto& distance) {
        bool kept = false, removed = false;
        for (const auto& p : polygon) {
            if (distance(p) >= 0.0) kept = true;
            else removed = true;
        }
        if (!removed) return;
        if (!kept) {
            polygon.clear();
            return;
        }
        clip_halfspace(polygon, scratch, distance);
        polygon.swap(scratch);
    };
    clip([&](const ProjectedVertex& p) {
        return p.pd - vp.near_plane;
    });
    clip([&](const ProjectedVertex& p) {
        return vp.far_plane - p.pd;
    });
    clip([&](const ProjectedVertex& p) {
        return p.pu + p.pd * tan_x;
    });
    clip([&](const ProjectedVertex& p) {
        return p.pd * tan_x - p.pu;
    });
    clip([&](const ProjectedVertex& p) {
        return p.pv + p.pd * tan_y;
    });
    clip([&](const ProjectedVertex& p) {
        return p.pd * tan_y - p.pv;
    });
}

// A world section plane expressed in one camera's coordinates: signed distance
// dot(p - point, normal) as an affine function of (pu, pv, pd). Positive = removed half.
struct CameraSection {
    double s0 = 0, kr = 0, ku = 0, kd = 0;
    double at(const ProjectedVertex& p) const { return s0 + p.pu * kr + p.pv * ku + p.pd * kd; }
    double at(double pu, double pv, double pd) const { return s0 + pu * kr + pv * ku + pd * kd; }
};

CameraSection camera_section(const ViewProjection& vp, const SectionSpec& s) {
    CameraSection cs;
    cs.s0 = rdot(rsub(vp.c, s.point), s.normal);
    cs.kr = rdot(vp.r, s.normal);
    cs.ku = rdot(vp.u, s.normal);
    cs.kd = rdot(vp.depth_axis, s.normal);
    return cs;
}

// Restrict segment parameter [t0,t1] to where the affine f(t) = fa + t*(fb-fa) is >= 0.
inline bool clip_segment_param(double fa, double fb, double& t0, double& t1) {
    if (fa < 0.0 && fb < 0.0) return false;
    if (fa >= 0.0 && fb >= 0.0) return t0 <= t1;
    const double t = fa / (fa - fb);
    if (fa < 0.0) t0 = std::max(t0, t);
    else t1 = std::min(t1, t);
    return t0 <= t1;
}

// Triangle normal from the index winding, flipped to agree with the body's shading normals
// when it carries them (tessellate.cpp writes outward-oriented normals per face orientation).
RV3 outward_triangle_normal(const aicm::AicmBody& b, uint32_t i0, uint32_t i1, uint32_t i2,
                            const RV3& fn) {
    if (b.nrm.size() != b.pos.size()) return fn;
    const RV3 s{(double)b.nrm[3 * i0] + b.nrm[3 * i1] + b.nrm[3 * i2],
                (double)b.nrm[3 * i0 + 1] + b.nrm[3 * i1 + 1] + b.nrm[3 * i2 + 1],
                (double)b.nrm[3 * i0 + 2] + b.nrm[3 * i1 + 2] + b.nrm[3 * i2 + 2]};
    return rdot(fn, s) < 0.0 ? RV3{-fn.x, -fn.y, -fn.z} : fn;
}

// A triangle is back-facing when its outward normal points away from the eye (perspective)
// or away from the scene->camera direction (orthographic).
inline bool faces_away(const ViewProjection& vp, const RV3& outward, const RV3& centroid) {
    return vp.perspective ? rdot(outward, rsub(vp.c, centroid)) < 0.0
                          : rdot(outward, vp.d) < 0.0;
}

struct ScreenPoint { double x, y; };

// The pixels whose centres can lie in a triangle.
struct PixelBounds {
    double x0, x1, y0, y1;  // of the triangle itself
    int minx, maxx, miny, maxy;
};

// By value these are one instruction; std::min and std::max can be a jump, and for a list a
// function call, on MSVC.
inline double lesser(double a, double b) { return b < a ? b : a; }
inline double greater(double a, double b) { return a < b ? b : a; }

// std::floor for a value that fits an int, without the function call.
inline int floor_to_int(double v) {
    const int i = (int)v;
    return i - (i > v);
}

// False when the triangle reaches no pixel centre, as most triangles of a finely meshed
// assembly do.
inline bool pixel_bounds(int W, int H, const ScreenPoint& a, const ScreenPoint& b,
                         const ScreenPoint& c, PixelBounds& out) {
    // Samples lie on the half-integer lattice. Leave a small tolerance on
    // shared edges and clamp before converting large off-screen coordinates.
    constexpr double eps = 1e-8;
    out.x0 = lesser(lesser(a.x, b.x), c.x);
    out.x1 = greater(greater(a.x, b.x), c.x);
    out.y0 = lesser(lesser(a.y, b.y), c.y);
    out.y1 = greater(greater(a.y, b.y), c.y);
    if (out.x1 < 0 || out.y1 < 0 || out.x0 > W || out.y0 > H) return false;
    // Bounds are clamped to screen coordinates before conversion. Integer
    // truncation of non-negative values gives the last covered pixel, and
    // advancing past a fractional lower bound gives the first one.
    auto first = [](double v) {
        const int i = (int)std::max(0.0, v);
        return i + (v > i);
    };
    if (out.x1 - 0.5 + eps < 0 || out.y1 - 0.5 + eps < 0) return false;
    out.minx = first(out.x0 - 0.5 - eps);
    out.maxx = (int)std::min(W - 1.0, out.x1 - 0.5 + eps);
    if (out.maxx < out.minx) return false;
    out.miny = first(out.y0 - 0.5 - eps);
    out.maxy = (int)std::min(H - 1.0, out.y1 - 0.5 + eps);
    return out.maxy >= out.miny;
}

// The one edge-function/depth raster path for both camera kinds: perspective interpolates
// reciprocal depth, orthographic its legacy linear depth. `plot(pixel_index, depth, a0, a1, a2)`
// receives each covered pixel centre (barycentrics a0..a2); it owns the depth test.
template <class Plot>
void raster_projected_triangle(const ViewProjection& vp, const ProjectedVertex& p0,
                               const ProjectedVertex& p1, const ProjectedVertex& p2,
                               double clip_depth, Plot&& plot,
                               const ScreenPoint* screen = nullptr, int first_row = 0,
                               int last_row = std::numeric_limits<int>::max()) {
    const int W = vp.W, H = vp.H;
    const bool perspective = vp.perspective;
    double su0, sv0, su1, sv1, su2, sv2;
    if (screen) {
        su0 = screen[0].x; sv0 = screen[0].y;
        su1 = screen[1].x; sv1 = screen[1].y;
        su2 = screen[2].x; sv2 = screen[2].y;
    } else {
        vp.to_screen(p0.pu, p0.pv, p0.pd, su0, sv0);
        vp.to_screen(p1.pu, p1.pv, p1.pd, su1, sv1);
        vp.to_screen(p2.pu, p2.pv, p2.pd, su2, sv2);
    }
    PixelBounds bounds;
    if (!pixel_bounds(W, H, {su0, sv0}, {su1, sv1}, {su2, sv2}, bounds)) return;
    const double x0 = bounds.x0, x1 = bounds.x1, y0 = bounds.y0, y1 = bounds.y1;
    const int minx = bounds.minx, maxx = bounds.maxx;
    const int miny = std::max(bounds.miny, first_row), maxy = std::min(bounds.maxy, last_row);
    if (miny > maxy) return;
    const double area = (su1 - su0) * (sv2 - sv0) - (su2 - su0) * (sv1 - sv0);
    if (!std::isfinite(area) || std::abs(area) < 1e-9) return;
    struct RasterEdge {
        double dx, dy, offset, inverse_area;
        double weight(double x, double y) const {
            return (dx * x + dy * y + offset) * inverse_area;
        }
    };
    auto edge = [area](double x0, double y0, double x1, double y1) {
        double direction = 1.0;
        if (x0 > x1 || (x0 == x1 && y0 > y1)) {
            std::swap(x0, x1);
            std::swap(y0, y1);
            direction = -1.0;
        }
        return RasterEdge{y0 - y1, x1 - x0, x0 * y1 - y0 * x1, direction / area};
    };
    // Canonical endpoints give adjacent triangles the same edge equation. Test
    // all three edges: deriving a2 as 1-a0-a1 can round below zero on a shared
    // diagonal and expose the opposite face through otherwise opaque geometry.
    const auto e0 = edge(su1, sv1, su2, sv2);
    const auto e1 = edge(su2, sv2, su0, sv0);
    const auto e2 = edge(su0, sv0, su1, sv1);
    const double d0 = perspective ? 1.0 / p0.pd : p0.pd;
    const double d1 = perspective ? 1.0 / p1.pd : p1.pd;
    const double d2 = perspective ? 1.0 / p2.pd : p2.pd;
    // For a thin triangle, bound each row by the two parallel lines
    // through its longest vertical span and its opposite vertex. Keep
    // a one-pixel margin and use the same three edge tests inside.
    const bool thin = maxx - minx >= 12 && y1 - y0 > 1 &&
                      std::abs(area) < 0.5 * (maxx - minx + 1) * (y1 - y0) &&
                      x0 > -1e7 && y0 > -1e7 && x1 < 1e7 && y1 < 1e7;
    double slope = 0, left = 0, right = 0;
    if (thin) {
        const double bottom = sv0 == y0 ? su0 : (sv1 == y0 ? su1 : su2);
        const double top = sv0 == y1 ? su0 : (sv1 == y1 ? su1 : su2);
        slope = (top - bottom) / (y1 - y0);
        const double a = su0 - slope * sv0, b = su1 - slope * sv1, c = su2 - slope * sv2;
        left = std::min({a, b, c}) - 1.0;
        right = std::max({a, b, c}) + 1.0;
    }
    for (int py = miny; py <= maxy; ++py) {
        const double fy = py + 0.5;
        int start = minx, end = maxx;
        if (thin) {
            start = std::max(start, (int)std::floor(left + slope * fy));
            end = std::min(end, (int)std::ceil(right + slope * fy));
        }
        for (int px = start; px <= end; ++px) {
            const double fx = px + 0.5;
            double a0 = e0.weight(fx, fy);
            double a1 = e1.weight(fx, fy);
            double a2 = e2.weight(fx, fy);
            if (a0 < 0 || a1 < 0 || a2 < 0) continue;
            double depth = a0 * d0 + a1 * d1 + a2 * d2;
            if (!perspective && depth > clip_depth) continue;
            plot((size_t)py * W + px, depth, a0, a1, a2);
        }
    }
}

// Thin ghost B-rep strokes: front edges are continuous; edges behind removed material
// are dashed and faint. Clip before stepping so a near-plane edge stays bounded.
void draw_dashed_segment(std::vector<unsigned char>& img, int W, int H, double x0, double y0,
                         double x1, double y1, const unsigned char col[3], int& phase,
                         bool dashed = true) {
    double t0 = 0.0, t1 = 1.0;
    if (!clip_segment_param(x0 + 1.0, x1 + 1.0, t0, t1) ||
        !clip_segment_param(W - x0, W - x1, t0, t1) ||
        !clip_segment_param(y0 + 1.0, y1 + 1.0, t0, t1) ||
        !clip_segment_param(H - y0, H - y1, t0, t1))
        return;
    const double ax = x0 + t0 * (x1 - x0), ay = y0 + t0 * (y1 - y0);
    const double bx = x0 + t1 * (x1 - x0), by = y0 + t1 * (y1 - y0);
    const int steps = std::max(1, (int)std::ceil(std::max(std::abs(bx - ax), std::abs(by - ay))));
    for (int i = 0; i < steps; ++i) {
        const double t = (double)i / steps;
        if (!dashed || (phase++ % 7) < 4)
            put_px(img, W, H, (int)std::floor(ax + t * (bx - ax)),
                   (int)std::floor(ay + t * (by - ay)), col[0], col[1], col[2]);
    }
}

// The cap has sparse low-contrast hatch; cut contours are inked after the ghost.
constexpr unsigned char kSectionCap[3] = {234, 199, 184};
constexpr unsigned char kSectionHatch[3] = {207, 164, 149};
constexpr unsigned char kSectionOutline[3] = {27, 31, 39};
constexpr unsigned char kSectionGhostFill[3] = {163, 183, 204};
constexpr unsigned char kSectionGhostEdge[3] = {112, 131, 151};
constexpr unsigned char kSectionGhostHidden[3] = {187, 196, 206};
constexpr int kSectionGhostAlpha = 67;
constexpr int kSectionHatchPitch = 13;

// Alternate hatch direction across a cut, using a tighter pitch at three-way
// junctions. Assign in viewport ID order, independent of draw order or gaps in
// the IDs. All islands of the same body keep the same pattern.
std::map<uint32_t, int> section_hatches(const std::vector<uint32_t>& caps, int W, int H) {
    std::map<uint32_t, std::set<uint32_t>> earlier;
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t i = (size_t)y * W + x;
            const uint32_t a = caps[i];
            if (!a) continue;
            auto edge = [&](uint32_t b) {
                if (b && b != a) earlier[std::max(a, b)].insert(std::min(a, b));
            };
            if (x) edge(caps[i - 1]);
            if (y) edge(caps[i - W]);
        }
    }
    std::map<uint32_t, int> styles;
    for (const auto& [id, neighbours] : earlier) {
        std::array<int, 4> used{};
        for (uint32_t other : neighbours) ++used[styles[other]];
        styles[id] = int(std::min_element(used.begin(), used.end()) - used.begin());
    }
    return styles;
}

// Two equally lit, parallel faces can be at different heights. Mark only the
// recessed side of a jump in visible depth. The two neighbouring slopes reject
// steep continuous faces, and a miss on either side never outlines empty space.
void shade_relief_edges(std::vector<unsigned char>& img, const std::vector<double>& z,
                        int W, int H, double scale, int samples) {
    const double pixel = samples / scale;
    std::vector<unsigned char> ink(z.size(), 0);
    auto check = [&](size_t i, size_t step) {
        const double a = z[i], b = z[i + step];
        const double gap = std::abs(a - b);
        if (gap <= pixel || a <= -1e29 || b <= -1e29) return;
        const double left = z[i - step], right = z[i + 2 * step];
        if (left <= -1e29 || right <= -1e29 ||
            gap <= 2 * std::max(std::abs(a - left), std::abs(right - b))) return;
        // A larger orthographic Z is closer. Cover one output pixel before
        // the optional 2x2 box filter, even when the step splits a pixel.
        ink[a < b ? i : i + step] = 1;
        if (samples == 2) ink[a < b ? i - step : i + 2 * step] = 1;
    };
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const size_t i = (size_t)y * W + x;
            if (x > 0 && x + 2 < W) check(i, 1);
            if (y > 0 && y + 2 < H) check(i, W);
        }
    for (size_t i = 0; i < ink.size(); ++i) {
        if (!ink[i]) continue;
        auto* rgb = img.data() + 3 * i;
        // Midway to light ink on dark finishes, black ink on light finishes.
        const int luma = 54 * rgb[0] + 183 * rgb[1] + 19 * rgb[2];
        const int line = luma < 96 * 256 ? 255 : 0;
        for (int ch = 0; ch < 3; ++ch)
            rgb[ch] = static_cast<unsigned char>((rgb[ch] + line) / 2);
    }
}

// Render the tessellated solids from an arbitrary camera direction into an RGB buffer (no file I/O),
// labelled + colour-coded like the legacy iso render. `header`, when non-empty, is blitted top-left
// (view name + units + bbox dims) so a multi-view contact sheet is self-describing. Returns false if
// essentially nothing was drawn. This is the shared core behind render_iso_png / doc_render_view /
// the contact sheet — one renderer, so headless and on-screen stay consistent.
//
// The three trailing params exist for doc_render_diff and are inert when omitted:
//   `body_alpha`   — per-body 0-255 opacity (parallel to `bodies`). A fragment from a body with
//                    alpha < 255 that PASSES the depth test blends into the existing pixel
//                    (out = (a*new + (255-a)*old)/255) instead of overwriting it, and still writes
//                    the z-buffer. A null/short vector, or alpha 255, is byte-identical to before.
//   `frame_from`   — frame the camera (world centre AND screen fit extents) on THIS body set rather
//                    than on the drawn one, so two renders of DIFFERENT body sets register
//                    pixel-for-pixel. Both fit loops honour it.
//   `min_painted`  — override the "nothing drawn" guard (default W*H/400). A changes_only diff of a
//                    small added boss is legitimately sparse and must not read as a failed render.
// The two after those serve close-up emphasis:
//   `focus`        — frame THIS world AABB instead of auto-fitting the geometry, optionally
//                    clipping away whatever sits in front of it (see RenderFocus).
//   `out_frame`    — receives the resolved projection so an overlay reprojects through the exact
//                    camera that produced these pixels.
//   `background`   — RGB triple (0-255) the frame is cleared to. Null keeps the historical flat
//                    245 light grey, so every legacy render stays byte-identical. The header,
//                    callouts and gizmo all carry their own dark halo/disc, so they stay
//                    readable over a dark field — a caller wanting a film-dark plate passes
//                    the colour instead of colour-keying the grey out afterwards.
//   `section`      — half-space cut (see SectionSpec): kept geometry shaded as usual, pixels whose
//                    nearest surviving fragment is a back face become the flat hatched CAP, a
//                    dark outline traces the cap and body boundaries, and the removed half is ghosted.
//                    Null draws exactly the legacy pixels.
//   `vertex_rgb`   — per body, 3 floats (0..1) per vertex: a scalar-field colouring (wall
//                    thickness). A body with a matching array is drawn in those interpolated
//                    colours instead of its base/appearance colour and orientation tint.
bool render_view_to_rgb(const std::vector<aicm::AicmBody>& bodies,
                        const std::vector<RenderLabel>& labels, int W, int H, RV3 viewDir,
                        const std::string& header, std::vector<unsigned char>& outImg,
                        bool annotate = true,
                        const std::vector<unsigned char>* body_alpha = nullptr,
                        const std::vector<aicm::AicmBody>* frame_from = nullptr,
                        int min_painted = -1,
                        const RenderFocus* focus = nullptr,
                        RenderFrame* out_frame = nullptr,
                        const PerspectiveCamera* perspective_camera = nullptr,
                        const unsigned char* background = nullptr,
                        const SectionSpec* section = nullptr,
                        const std::vector<std::vector<float>>* vertex_rgb = nullptr,
                        int relief_samples = 0,
                        RenderPixels* pixels = nullptr) {
    const bool perspective = perspective_camera != nullptr;
    // Camera framing reference: the drawn set unless the caller supplied a stable frame set.
    const std::vector<aicm::AicmBody>& frame_bodies =
        (frame_from && !frame_from->empty()) ? *frame_from : bodies;
    RV3 lo{1e30, 1e30, 1e30}, hi{-1e30, -1e30, -1e30};
    bool any = false;
    for (const auto& b : frame_bodies)
        for (size_t i = 0; i + 2 < b.pos.size(); i += 3) {
            lo.x = std::min(lo.x, (double)b.pos[i]);     hi.x = std::max(hi.x, (double)b.pos[i]);
            lo.y = std::min(lo.y, (double)b.pos[i + 1]); hi.y = std::max(hi.y, (double)b.pos[i + 1]);
            lo.z = std::min(lo.z, (double)b.pos[i + 2]); hi.z = std::max(hi.z, (double)b.pos[i + 2]);
            any = true;
        }
    if (!any) return false;
    ViewProjection vp;
    if (perspective) {
        // An exact camera uses the requested up to derive the same right/true-up basis as
        // CameraPose; see perspective_view_projection.
        vp = perspective_view_projection(*perspective_camera, W, H);
    } else {
        vp.W = W;
        vp.H = H;
        vp.c = focus ? RV3{(focus->lo.x + focus->hi.x) / 2,
                           (focus->lo.y + focus->hi.y) / 2,
                           (focus->lo.z + focus->hi.z) / 2}
                     : RV3{(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
        RV3 legacy_dir = rnorm(viewDir);  // legacy view dir (scene -> camera)
        if (rdot(legacy_dir, legacy_dir) < 0.5)
            legacy_dir = rnorm({1.0, 1.0, 0.8});  // degenerate legacy spec -> iso
        // Legacy views retain their robust world-up choice byte-for-byte.
        const RV3 upRef = (std::abs(legacy_dir.z) > 0.985) ? RV3{0, 1, 0} : RV3{0, 0, 1};
        vp.d = legacy_dir;
        vp.depth_axis = legacy_dir;
        vp.r = rnorm(rcross(upRef, legacy_dir));
        vp.u = rcross(legacy_dir, vp.r);
    }
    const RV3 c = vp.c, d = vp.d, r = vp.r, u = vp.u;
    RV3 light = rnorm({0.4, 0.5, 1.0});
    auto proj = [&](double x, double y, double z, double& pu, double& pv, double& pd) {
        vp.project(x, y, z, pu, pv, pd);
    };
    double minu = 1e30, maxu = -1e30, minv = 1e30, maxv = -1e30;
    // Perspective poses are authoritative and never enter either fitting loop.
    if (!perspective && focus) {
        for (int k = 0; k < 8; ++k) {
            double pu, pv, pd;
            proj((k & 1) ? focus->hi.x : focus->lo.x,
                 (k & 2) ? focus->hi.y : focus->lo.y,
                 (k & 4) ? focus->hi.z : focus->lo.z, pu, pv, pd);
            minu = std::min(minu, pu); maxu = std::max(maxu, pu);
            minv = std::min(minv, pv); maxv = std::max(maxv, pv);
        }
        const double span = std::max({maxu - minu, maxv - minv, 1e-3});
        if (maxu - minu < span * 0.02) { double m = (minu + maxu) / 2; minu = m - span * 0.01; maxu = m + span * 0.01; }
        if (maxv - minv < span * 0.02) { double m = (minv + maxv) / 2; minv = m - span * 0.01; maxv = m + span * 0.01; }
        const double pad = std::max(focus->margin, 0.0);
        const double du = (maxu - minu) * pad, dv = (maxv - minv) * pad;
        minu -= du; maxu += du; minv -= dv; maxv += dv;
    } else if (!perspective) {
        for (const auto& b : frame_bodies)
            for (size_t i = 0; i + 2 < b.pos.size(); i += 3) {
                double pu, pv, pd; proj(b.pos[i], b.pos[i + 1], b.pos[i + 2], pu, pv, pd);
                minu = std::min(minu, pu); maxu = std::max(maxu, pu);
                minv = std::min(minv, pv); maxv = std::max(maxv, pv);
            }
    }
    if (!perspective) {
        const double fit = focus ? 1.0 : 0.85;
        vp.scale = fit * std::min(W / std::max(maxu - minu, 1e-6),
                                  H / std::max(maxv - minv, 1e-6));
        vp.cu = (minu + maxu) / 2;
        vp.cv = (minv + maxv) / 2;
    }
    const double scale = vp.scale, cu = vp.cu, cv = vp.cv;
    // Legacy focus cutaway depth. Perspective clipping is handled against near/far below.
    double clip_depth = 1e30;
    if (!perspective && focus && focus->clip_near) {
        double dmax = -1e30;
        for (int k = 0; k < 8; ++k) {
            double pu, pv, pd;
            proj((k & 1) ? focus->hi.x : focus->lo.x,
                 (k & 2) ? focus->hi.y : focus->lo.y,
                 (k & 4) ? focus->hi.z : focus->lo.z, pu, pv, pd);
            dmax = std::max(dmax, pd);
        }
        clip_depth = dmax;
    }
    if (out_frame)
        *out_frame = RenderFrame{c, r, u, d, scale, cu, cv, W, H, clip_depth,
                                 clip_depth < 1e29, {}, {}, {}};
    auto toScreen = [&](double pu, double pv, double pd, double& sx, double& sy) {
        vp.to_screen(pu, pv, pd, sx, sy);
    };
    // Clear to the requested background (default: the historical flat 245 light grey). A grey
    // triple still takes the single-value fill, so the common case allocates and writes once.
    const unsigned char bg_rgb[3] = {background ? background[0] : (unsigned char)245,
                                     background ? background[1] : (unsigned char)245,
                                     background ? background[2] : (unsigned char)245};
    std::vector<unsigned char> img;
    if (bg_rgb[0] == bg_rgb[1] && bg_rgb[1] == bg_rgb[2]) {
        img.assign((size_t)W * H * 3, bg_rgb[0]);
    } else {
        img.resize((size_t)W * H * 3);
        for (size_t p = 0; p + 2 < img.size(); p += 3) {
            img[p] = bg_rgb[0];
            img[p + 1] = bg_rgb[1];
            img[p + 2] = bg_rgb[2];
        }
    }
    std::vector<double> zbuf((size_t)W * H, -1e30);
    // The principal-face query is on the last shape. Keep its winning face IDs
    // so a centroid in a bore or behind a boss never labels the wrong surface.
    std::vector<int> winner(labels.empty() ? 0 : zbuf.size());
    if (pixels) pixels->face.assign(zbuf.size(), -1);
    long painted = 0;
    // Section cap and the nearest removed-half depth (for solid/dashed ghost edges).
    CameraSection cut;
    // Zero is uncut. The winning body's viewport ID survives filtered assembly
    // previews, unlike its position in the rendered subset or a local face ID.
    std::vector<uint32_t> cap_body;
    std::vector<double> ghost_depth;
    if (section) {
        cut = camera_section(vp, *section);
        cap_body.assign((size_t)W * H, 0);
        if (section->ghost) ghost_depth.assign((size_t)W * H, -1e30);
    }
    // Every vertex of a body in this view, shared by the triangles around it.
    struct ViewVertex { double pu, pv, pd; ScreenPoint at; };
    // A triangle that can cover a pixel. `whole` ones need no clipping.
    struct ViewTriangle { size_t t; int face; uint32_t appearance; int first_row, last_row; bool whole; };
    struct BodyView {
        std::vector<ViewVertex> seen;
        std::vector<ViewTriangle> triangles;
        std::vector<unsigned char> face_tint;   // 3 bytes per FaceRec
        std::vector<char> face_tinted;          // 1 per FaceRec
    };
    auto prepare_body = [&](const aicm::AicmBody& b, BodyView& view) {
        // GSL render fix — decide the orientation hue ONCE per B-REP FACE, not per triangle.
        // The old code fed each triangle's own geometric normal to orient_tint, so a single
        // curved face (whose triangles point every which way) came back SPLATTERED with
        // red/green/blue patches wherever a triangle happened to cross the 0.92 axis threshold
        // (the impeller-blade / vase-wall blotch). Now: only a PLANAR FaceRec (surf_type 0) is
        // eligible, and its hue is taken from the face's averaged normal — so a flat principal
        // face is cleanly tinted and every curved face stays neutral grey. Triangles with no
        // FaceRec (raw mesh imports) fall back to the per-triangle path inside the loop.
        const size_t ntri = b.idx.size() / 3;
        std::vector<int> face_of_tri(ntri, -1);
        std::vector<unsigned char>& face_tint = view.face_tint;
        std::vector<char>& face_tinted = view.face_tinted;
        face_tint.clear();
        face_tinted.clear();
        face_tint.reserve(b.faces.size() * 3);
        face_tinted.reserve(b.faces.size());
        for (size_t fi = 0; fi < b.faces.size(); ++fi) {
            const aicm::FaceRec& fr = b.faces[fi];
            const size_t last = std::min<size_t>((size_t)fr.first_tri + fr.tri_count, ntri);
            RV3 acc{0, 0, 0};
            size_t used = 0;
            for (size_t tri = fr.first_tri; tri < last; ++tri) {
                face_of_tri[tri] = (int)fi;
                if (fr.surf_type != 0) continue;  // only a flat face has a hue
                const size_t t = tri * 3;
                const uint32_t a = b.idx[t], c1 = b.idx[t + 1], c2 = b.idx[t + 2];
                if (3u * a + 2 >= b.pos.size() || 3u * c1 + 2 >= b.pos.size() ||
                    3u * c2 + 2 >= b.pos.size())
                    continue;
                RV3 p0{b.pos[3 * a], b.pos[3 * a + 1], b.pos[3 * a + 2]};
                RV3 p1{b.pos[3 * c1], b.pos[3 * c1 + 1], b.pos[3 * c1 + 2]};
                RV3 p2{b.pos[3 * c2], b.pos[3 * c2 + 1], b.pos[3 * c2 + 2]};
                RV3 n = rnorm(rcross(rsub(p1, p0), rsub(p2, p0)));
                acc.x += n.x; acc.y += n.y; acc.z += n.z; ++used;
            }
            unsigned char tint[3] = {0, 0, 0};
            bool tinted = false;
            // Only flat (planar) faces carry an orientation hue; curved faces stay neutral.
            if (fr.surf_type == 0 && used > 0) {
                RV3 mn = rnorm({acc.x, acc.y, acc.z});
                if (orient_tint(mn.x, mn.y, mn.z, tint)) tinted = true;
            }
            face_tint.push_back(tint[0]); face_tint.push_back(tint[1]); face_tint.push_back(tint[2]);
            face_tinted.push_back(tinted ? 1 : 0);
        }
        std::vector<ViewVertex>& seen = view.seen;
        seen.resize(b.pos.size() / 3);
        for (size_t v = 0; v < seen.size(); ++v) {
            ViewVertex& q = seen[v];
            proj(b.pos[3 * v], b.pos[3 * v + 1], b.pos[3 * v + 2], q.pu, q.pv, q.pd);
            toScreen(q.pu, q.pv, q.pd, q.at.x, q.at.y);
        }
        const auto inside = [&](const ViewVertex& q) {
            return inside_frustum(vp, {q.pu, q.pv, q.pd, 0});
        };
        view.triangles.clear();
        size_t appearance_index = 0;
        for (size_t t = 0; t + 2 < b.idx.size(); t += 3) {
            uint32_t i0 = b.idx[t], i1 = b.idx[t + 1], i2 = b.idx[t + 2];
            if (3u * i0 + 2 >= b.pos.size() || 3u * i1 + 2 >= b.pos.size() ||
                3u * i2 + 2 >= b.pos.size())
                continue;
            const bool in_frame = !perspective || (inside(seen[i0]) && inside(seen[i1]) &&
                                                   inside(seen[i2]));
            const bool whole = in_frame && !section;
            const int fidx = (t / 3 < face_of_tri.size()) ? face_of_tri[t / 3] : -1;
            if (fidx >= 0) {
                const uint32_t face_id = b.faces[static_cast<size_t>(fidx)].face_id;
                while (appearance_index < b.appearance_regions.size() &&
                       static_cast<uint64_t>(b.appearance_regions[appearance_index].first_face) +
                           b.appearance_regions[appearance_index].face_count <= face_id)
                    ++appearance_index;
            }
            PixelBounds bounds;
            int first_row = 0, last_row = H - 1;
            if (whole) {
                if (!pixel_bounds(W, H, seen[i0].at, seen[i1].at, seen[i2].at, bounds)) continue;
                first_row = bounds.miny;
                last_row = bounds.maxy;
            } else if (in_frame) {
                // What the section leaves of it stays in these rows, but for the rounding.
                const double y0 = seen[i0].at.y, y1 = seen[i1].at.y, y2 = seen[i2].at.y;
                first_row = (int)std::clamp(lesser(lesser(y0, y1), y2) - 2.0, 0.0, H - 1.0);
                last_row = (int)std::clamp(greater(greater(y0, y1), y2) + 2.0, 0.0, H - 1.0);
            }
            view.triangles.push_back({t, fidx, static_cast<uint32_t>(appearance_index), first_row,
                                      last_row, whole});
        }
    };
    std::vector<int32_t> faces_before;
    if (pixels)
        for (const aicm::AicmBody& b : bodies) {
            faces_before.push_back(pixels->faces);
            // A body without triangles has no faces in the display mesh either.
            if (!b.pos.empty() && !b.idx.empty())
                pixels->faces += static_cast<int32_t>(b.faces.size());
        }
    std::vector<BodyView> prepared;
    // Draws the prepared bodies [from, to) in the given rows, and returns the pixels painted.
    auto draw_rows = [&](size_t from, size_t to, int first_row, int last_row) {
        long painted = 0;
        int face = 0;
        int32_t mesh_face = -1;
        uint32_t triangle_cap = 0;
        // Reuse both clipping buffers across triangles, including the ghost pass.
        std::vector<ProjectedVertex> polygon, scratch;
        // Projection/clipping feeds the one shared edge-function/depth raster path; this plot
        // owns the depth test, Gouraud shade and alpha blend.
        auto raster_triangle = [&](const ProjectedVertex& p0, const ProjectedVertex& p1,
                                   const ProjectedVertex& p2, double cr, double cg, double cb,
                                   unsigned char balpha, bool vertex_colored,
                                   const ScreenPoint* screen = nullptr) {
            raster_projected_triangle(
                vp, p0, p1, p2, clip_depth,
                [&](size_t pi, double depth, double a0, double a1, double a2) {
                    if (depth > zbuf[pi]) {
                        zbuf[pi] = depth;
                        if (!winner.empty()) winner[pi] = face;
                        if (pixels) pixels->face[pi] = triangle_cap ? -2 : mesh_face;
                        // Gouraud: the diffuse term is interpolated, the base colour is flat
                        // unless the body carries per-vertex colours.
                        const double lam = a0 * p0.lam + a1 * p1.lam + a2 * p2.lam;
                        double r0 = cr, g0 = cg, b0 = cb;
                        if (vertex_colored) {
                            r0 = a0 * p0.rgb[0] + a1 * p1.rgb[0] + a2 * p2.rgb[0];
                            g0 = a0 * p0.rgb[1] + a1 * p1.rgb[1] + a2 * p2.rgb[1];
                            b0 = a0 * p0.rgb[2] + a1 * p1.rgb[2] + a2 * p2.rgb[2];
                        }
                        const unsigned char R = (unsigned char)std::clamp(r0 * 255 * lam, 0.0, 255.0);
                        const unsigned char G = (unsigned char)std::clamp(g0 * 255 * lam, 0.0, 255.0);
                        const unsigned char B = (unsigned char)std::clamp(b0 * 255 * lam, 0.0, 255.0);
                        if (balpha >= 255) {
                            img[pi * 3] = R; img[pi * 3 + 1] = G; img[pi * 3 + 2] = B;
                        } else {
                            const int a = balpha, ia = 255 - balpha;
                            img[pi * 3] = (unsigned char)((a * R + ia * img[pi * 3]) / 255);
                            img[pi * 3 + 1] = (unsigned char)((a * G + ia * img[pi * 3 + 1]) / 255);
                            img[pi * 3 + 2] = (unsigned char)((a * B + ia * img[pi * 3 + 2]) / 255);
                        }
                        if (section) cap_body[pi] = triangle_cap;
                        ++painted;
                    }
                },
                screen, first_row, last_row);
        };
        for (size_t bi = from; bi < to; ++bi) {
            const aicm::AicmBody& b = bodies[bi];
            const BodyView& body_view = prepared[bi - from];
            const std::vector<ViewVertex>& seen = body_view.seen;
            const std::vector<unsigned char>& face_tint = body_view.face_tint;
            const std::vector<char>& face_tinted = body_view.face_tinted;
            const unsigned char balpha =
                (body_alpha && bi < body_alpha->size()) ? (*body_alpha)[bi] : (unsigned char)255;
            double br = b.color[0], bg = b.color[1], bb = b.color[2];
            const float* vcol = (vertex_rgb && bi < vertex_rgb->size() &&
                                 (*vertex_rgb)[bi].size() == b.pos.size())
                                    ? (*vertex_rgb)[bi].data()
                                    : nullptr;
            for (const ViewTriangle& triangle : body_view.triangles) {
                if (triangle.first_row > last_row || triangle.last_row < first_row) continue;
                const size_t t = triangle.t;
                const int fidx = triangle.face;
                const size_t appearance_index = triangle.appearance;
                const bool whole = triangle.whole;
                const uint32_t i0 = b.idx[t], i1 = b.idx[t + 1], i2 = b.idx[t + 2];
                ProjectedVertex p0, p1, p2;
                p0.pu = seen[i0].pu; p0.pv = seen[i0].pv; p0.pd = seen[i0].pd;
                p1.pu = seen[i1].pu; p1.pv = seen[i1].pv; p1.pd = seen[i1].pd;
                p2.pu = seen[i2].pu; p2.pv = seen[i2].pv; p2.pd = seen[i2].pd;
                const ScreenPoint screen[3] = {seen[i0].at, seen[i1].at, seen[i2].at};
                RV3 w0{b.pos[3 * i0], b.pos[3 * i0 + 1], b.pos[3 * i0 + 2]};
                RV3 w1{b.pos[3 * i1], b.pos[3 * i1 + 1], b.pos[3 * i1 + 2]};
                RV3 w2{b.pos[3 * i2], b.pos[3 * i2 + 1], b.pos[3 * i2 + 2]};
                RV3 fn = rnorm(rcross(rsub(w1, w0), rsub(w2, w0)));
                // Diffuse term per VERTEX when the body carries shading normals (`nrm`, filled by
                // core/geom/tessellate.cpp — smooth across a tessellated cylinder/fillet/tread and
                // split at creases), so a curved band reads as curved instead of as facets. Bodies
                // without normals keep the flat geometric term byte-for-byte.
                const bool smooth = b.nrm.size() == b.pos.size();
                const auto vertex_lam = [&](uint32_t vi) {
                    const RV3 n = smooth ? rnorm(RV3{b.nrm[3 * vi], b.nrm[3 * vi + 1],
                                                     b.nrm[3 * vi + 2]})
                                         : fn;
                    return 0.35 + 0.65 * std::max(0.0, std::abs(rdot(n, light)));
                };
                const double lam0 = vertex_lam(i0), lam1 = vertex_lam(i1), lam2 = vertex_lam(i2);
                // Orientation colour-coding: blend a flat principal face toward its direction hue
                // (curved/oblique faces stay the neutral body colour) so the vision model can read
                // which way each face points at a glance.
                double cr = br, cg = bg, cb = bb;
                unsigned char tint[3];
                bool use_tint = false;
                face = (bi + 1 == bodies.size() && fidx >= 0) ? (int)b.faces[fidx].face_id : 0;
                if (pixels) mesh_face = fidx >= 0 ? faces_before[bi] + fidx : -1;
                if (fidx >= 0) {
                    const uint32_t face_id = b.faces[static_cast<size_t>(fidx)].face_id;
                    if (appearance_index < b.appearance_regions.size() &&
                        b.appearance_regions[appearance_index].first_face <= face_id) {
                        const auto& appearance = b.appearance_regions[appearance_index];
                        cr = appearance.color[0];
                        cg = appearance.color[1];
                        cb = appearance.color[2];
                    }
                    // Per-FACE decision (kills the curved-face blotch): use the face's precomputed hue.
                    if (face_tinted[fidx]) {
                        tint[0] = face_tint[3 * fidx];
                        tint[1] = face_tint[3 * fidx + 1];
                        tint[2] = face_tint[3 * fidx + 2];
                        use_tint = true;
                    }
                } else if (orient_tint(fn.x, fn.y, fn.z, tint)) {
                    use_tint = true;  // raw mesh body (no FaceRec) -> legacy per-triangle behaviour
                }
                if (use_tint && annotate && !vcol) {  // tint is an annotation — off for clean shots
                    const double mix = 0.55;
                    cr = (1 - mix) * cr + mix * (tint[0] / 255.0);
                    cg = (1 - mix) * cg + mix * (tint[1] / 255.0);
                    cb = (1 - mix) * cb + mix * (tint[2] / 255.0);
                }
                p0.lam = lam0; p1.lam = lam1; p2.lam = lam2;
                if (vcol)
                    for (int c = 0; c < 3; ++c) {
                        p0.rgb[c] = vcol[3 * i0 + c];
                        p1.rgb[c] = vcol[3 * i1 + c];
                        p2.rgb[c] = vcol[3 * i2 + c];
                    }
                if (whole) {
                    raster_triangle(p0, p1, p2, cr, cg, cb, balpha, vcol != nullptr, screen);
                    continue;
                }
                polygon.assign({p0, p1, p2});
                if (perspective) clip_to_frustum(vp, polygon, scratch);
                if (polygon.size() < 3) continue;
                if (section) {
                    if (section->ghost) {
                        clip_halfspace(polygon, scratch, [&](const ProjectedVertex& p) { return cut.at(p); });
                        const auto& removed = scratch;
                        for (size_t k = 1; k + 1 < removed.size(); ++k)
                            raster_projected_triangle(
                                vp, removed[0], removed[k], removed[k + 1], clip_depth,
                                [&](size_t pi, double depth, double, double, double) {
                                    ghost_depth[pi] = std::max(ghost_depth[pi], depth);
                                }, nullptr, first_row, last_row);
                    }
                    clip_halfspace(polygon, scratch, [&](const ProjectedVertex& p) { return -cut.at(p); });
                    polygon.swap(scratch);
                    const RV3 centroid{(w0.x + w1.x + w2.x) / 3.0, (w0.y + w1.y + w2.y) / 3.0,
                                       (w0.z + w1.z + w2.z) / 3.0};
                    triangle_cap = faces_away(vp, outward_triangle_normal(b, i0, i1, i2, fn),
                                              centroid) ? b.body_id : 0;
                }
                for (size_t k = 1; k + 1 < polygon.size(); ++k)
                    raster_triangle(polygon[0], polygon[k], polygon[k + 1], cr, cg, cb, balpha,
                                    vcol != nullptr);
            }
        }
        return painted;
    };
    // The bodies are prepared several at a time and then drawn in their order. A row belongs to
    // one task, so every pixel sees the triangles in that order too. A tile of a contact sheet
    // is a task itself, and one body at a time then stays in the cache.
    auto& pool = chudware::pool::shared();
    const bool alone = pool.in_worker();
    const size_t most_vertices = alone ? 1 : 500000;
    constexpr int kFewestRows = 16;
    const int bands = alone ? 1 : std::clamp(H / kFewestRows, 1, pool.max_workers());
    for (size_t from = 0, to = 0; from < bodies.size(); from = to) {
        size_t vertices = 0;
        while (to < bodies.size() && (to == from || vertices < most_vertices))
            vertices += bodies[to++].pos.size() / 3;
        if (prepared.size() < to - from) prepared.resize(to - from);
        pool.parallel_for(static_cast<int>(to - from), [&](int i) {
            prepare_body(bodies[from + static_cast<size_t>(i)], prepared[static_cast<size_t>(i)]);
        });
        std::vector<long> painted_in(static_cast<size_t>(bands), 0);
        pool.parallel_for(bands, [&](int band) {
            painted_in[static_cast<size_t>(band)] =
                draw_rows(from, to, band * H / bands, (band + 1) * H / bands - 1);
        });
        for (long count : painted_in) painted += count;
    }
    const long paint_floor = (min_painted >= 0) ? (long)min_painted : (long)(W * H) / 400;
    if (painted < paint_floor) return false;  // ~nothing drawn — treat as failed render

    if (pixels) {
        pixels->depth = zbuf;
        pixels->cap = cap_body;
    }
    if (relief_samples) shade_relief_edges(img, zbuf, W, H, scale, relief_samples);

    // ---- section overlay: cap fill + hatch, ghost, then the cut outline ------
    if (section) {
        std::map<uint32_t, int> styles;
        if (section->hatch && bodies.size() > 1) styles = section_hatches(cap_body, W, H);
        for (int py = 0; py < H; ++py)
            for (int px = 0; px < W; ++px) {
                const size_t pi = (size_t)py * W + px;
                if (!cap_body[pi]) continue;
                const auto it = styles.find(cap_body[pi]);
                const int style = it == styles.end() ? 0 : it->second;
                const int pitch = (style & 2) ? 9 : kSectionHatchPitch;
                const int stripe = (style & 1) ? px - py : px + py;
                const bool hatch_px = section->hatch && stripe % pitch == 0;
                const unsigned char* col = hatch_px ? kSectionHatch : kSectionCap;
                img[pi * 3] = col[0]; img[pi * 3 + 1] = col[1]; img[pi * 3 + 2] = col[2];
            }
        if (out_frame) out_frame->section_hatches = std::move(styles);
        // Draw the cut boundary after the removed-half ghost so it remains the darkest
        // continuous contour even where an outer ghost edge crosses the plane.
        if (section->ghost) {
            const int a = kSectionGhostAlpha, ia = 255 - kSectionGhostAlpha;
            for (size_t pi = 0; pi < ghost_depth.size(); ++pi) {
                if (ghost_depth[pi] <= -1e29) continue;
                for (int ch = 0; ch < 3; ++ch)
                    img[pi * 3 + ch] =
                        (unsigned char)((a * kSectionGhostFill[ch] + ia * img[pi * 3 + ch]) / 255);
            }
            // Removed-half edges inherit the ghost's depth: its visible silhouette and
            // B-rep boundaries are solid, edges occluded by removed material are dashed.
            for (const aicm::AicmBody& b : bodies)
                for (const aicm::EdgeRec& er : b.edges) {
                    int phase = 0;
                    for (uint32_t k = 0; k + 1 < er.pt_count; ++k) {
                        const size_t ia3 = 3 * ((size_t)er.first_pt + k);
                        const size_t ib3 = ia3 + 3;
                        if (ib3 + 2 >= b.edge_pts.size()) break;
                        double au, av, ad, bu, bv, bd;
                        proj(b.edge_pts[ia3], b.edge_pts[ia3 + 1], b.edge_pts[ia3 + 2], au, av, ad);
                        proj(b.edge_pts[ib3], b.edge_pts[ib3 + 1], b.edge_pts[ib3 + 2], bu, bv, bd);
                        double t0 = 0.0, t1 = 1.0;
                        if (!clip_segment_param(cut.at(au, av, ad), cut.at(bu, bv, bd), t0, t1))
                            continue;
                        if (perspective &&
                            (!clip_segment_param(ad - vp.near_plane, bd - vp.near_plane, t0, t1) ||
                             !clip_segment_param(vp.far_plane - ad, vp.far_plane - bd, t0, t1)))
                            continue;
                        if (!perspective && clip_depth < 1e29 &&
                            !clip_segment_param(clip_depth - ad, clip_depth - bd, t0, t1))
                            continue;
                        double x0, y0, x1, y1;
                        toScreen(au + t0 * (bu - au), av + t0 * (bv - av), ad + t0 * (bd - ad),
                                 x0, y0);
                        toScreen(au + t1 * (bu - au), av + t1 * (bv - av), ad + t1 * (bd - ad),
                                 x1, y1);
                        const double mid_depth = perspective
                            ? 1.0 / std::max(0.5 * (1.0 / (ad + t0 * (bd - ad)) +
                                                    1.0 / (ad + t1 * (bd - ad))), 1e-12)
                            : 0.5 * ((ad + t0 * (bd - ad)) + (ad + t1 * (bd - ad)));
                        const int mx = std::clamp((int)((x0 + x1) * 0.5), 0, W - 1);
                        const int my = std::clamp((int)((y0 + y1) * 0.5), 0, H - 1);
                        const double g = ghost_depth[(size_t)my * W + mx];
                        const bool front = g <= -1e29 || (perspective
                            ? 1.0 / mid_depth >= g * 0.993
                            : mid_depth >= g - std::max(1e-5, (maxu - minu) * 0.003));
                        draw_dashed_segment(img, W, H, x0, y0, x1, y1,
                                            front ? kSectionGhostEdge : kSectionGhostHidden,
                                            phase, !front);
                    }
                }
        }
        for (int py = 0; py < H; ++py)
            for (int px = 0; px < W; ++px) {
                const uint32_t body = cap_body[(size_t)py * W + px];
                if (!body) continue;
                bool boundary = false;
                for (int oy = -1; oy <= 1 && !boundary; ++oy)
                    for (int ox = -1; ox <= 1; ++ox) {
                        const int qx = px + ox, qy = py + oy;
                        if (qx < 0 || qy < 0 || qx >= W || qy >= H) continue;
                        const uint32_t other = cap_body[(size_t)qy * W + qx];
                        // Ink a contact only on its left or upper side. The
                        // back wall can change face within one continuous cut.
                        if (!other || (other != body && ox + oy == 1)) boundary = true;
                    }
                if (boundary)
                    put_px(img, W, H, px, py, kSectionOutline[0],
                           kSectionOutline[1], kSectionOutline[2]);
            }
    }

    // Native and downstream overlays share the same occupied pixels. Keep a
    // gutter around each word and its leader, including the header and axes.
    auto model_px = [&](size_t pi) {
        return zbuf[pi] > -1e29 || (!cap_body.empty() && cap_body[pi]) ||
               (!ghost_depth.empty() && ghost_depth[pi] > -1e29);
    };
    auto reserve = [&](int x0, int y0, int x1, int y1) {
        if (out_frame) out_frame->annotation_rects.push_back({x0, y0, x1, y1});
        if (winner.empty()) return;
        for (int y = std::max(0, y0 - 3); y <= std::min(H - 1, y1 + 3); ++y)
            for (int x = std::max(0, x0 - 3); x <= std::min(W - 1, x1 + 3); ++x)
                winner[(size_t)y * W + x] = -1;
    };
    auto free_corner = [&](int x0, int y0, int x1, int y1) {
        if (x0 < 0 || y0 < 0 || x1 >= W || y1 >= H) return false;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x)
                if (model_px((size_t)y * W + x)) return false;
        reserve(x0, y0, x1, y1);
        return true;
    };
    // Keep the native bitmap lettering on a consistent dark ground.
    auto plate = [&](int x, int y, int w, int h) {
        for (int j = y; j < y + h; ++j)
            for (int i = x; i < x + w; ++i)
                put_px(img, W, H, i, j, 24, 26, 32);
    };
    const auto title = sanitize_label(header);
    const bool show_title = !title.empty() && free_corner(0, 0, 10 + 12 * (int)title.size(), 23);
    const bool show_axes = annotate && (!show_title || H >= 102) && free_corner(0, H - 74, 83, H - 1);
    std::vector<int> busy_sat;
    auto S = [&](int x, int y) { return busy_sat[(size_t)y * (W + 1) + x]; };
    auto build_busy = [&]() {
        busy_sat.assign((size_t)(W + 1) * (H + 1), 0);
        for (int y = 0; y < H; ++y) {
            int row = 0;
            for (int x = 0; x < W; ++x) {
                size_t pi = (size_t)y * W + x;
                row += model_px(pi) || winner[pi] < 0;
                busy_sat[(size_t)(y + 1) * (W + 1) + x + 1] = S(x + 1, y) + row;
            }
        }
    };
    for (const RenderLabel& lb : labels) {
        if (rdot(lb.normal, d) < 0.15) continue;  // face points away from camera -> skip
        // A face whose anchor lies in the sectioned-away half is no longer there to label.
        if (section && rdot(rsub(lb.anchor, section->point), section->normal) > 0.0) continue;
        double pu, pv, pd, sx, sy;
        proj(lb.anchor.x, lb.anchor.y, lb.anchor.z, pu, pv, pd);
        if (perspective) {
            const double half_width_at_depth = pd * W * 0.5 / scale;
            const double half_height_at_depth = pd * H * 0.5 / scale;
            if (pd < perspective_camera->near_plane || pd > perspective_camera->far_plane ||
                std::abs(pu) > half_width_at_depth || std::abs(pv) > half_height_at_depth)
                continue;
        }
        toScreen(pu, pv, pd, sx, sy);
        int ix = (int)std::lround(sx), iy = (int)std::lround(sy);
        // A close-up must not acquire labels for faces outside the crop.
        if (ix < 0 || ix >= W || iy < 0 || iy >= H) continue;
        if (lb.face_id <= 0) continue;
        // Pick the nearest visible patch large enough for the dot. A thin
        // projection can still take a smaller dot, but never one on another face.
        // Bias the search toward the outward side, away from a central bore.
        ix += (int)std::lround(12 * rdot(lb.normal, r));
        iy -= (int)std::lround(12 * rdot(lb.normal, u));
        int radius = 0, ax = 0, ay = 0;
        for (int rad : {4, 2}) {
            int nearest = std::numeric_limits<int>::max();
            for (int y = rad; y < H - rad; ++y)
                for (int x = rad; x < W - rad; ++x) {
                    const int dist = (x - ix) * (x - ix) + (y - iy) * (y - iy);
                    if (dist >= nearest || winner[y * W + x] != lb.face_id) continue;
                    bool clear = true;
                    for (int j = y - rad; clear && j <= y + rad; ++j)
                        for (int i = x - rad; i <= x + rad; ++i)
                            if (winner[j * W + i] != lb.face_id) { clear = false; break; }
                    if (clear) { nearest = dist; ax = x; ay = y; radius = rad; }
                }
            if (radius) break;
        }
        if (!radius) continue;
        ix = ax;
        iy = ay;
        build_busy();
        const int tw = 12 * (int)lb.text.size() + 6, th = 20;
        const int step = std::max(2, std::min(W, H) / 120);
        double best = std::numeric_limits<double>::infinity();
        int bx = 0, by = 0, lx = 0, ly = 0;
        // As well as length, charge for crossing unrelated faces. Reject a
        // leader outright if it touches any earlier annotation.
        for (int y = 3; y + th + 3 <= H; y += step)
            for (int x = 3; x + tw + 3 <= W; x += step) {
                const int x1 = x + tw + 3, y1 = y + th + 3;
                if (S(x1, y1) - S(x - 3, y1) - S(x1, y - 3) + S(x - 3, y - 3)) continue;
                const int dx = std::clamp(ix, x - 4, x + tw + 3) - ix;
                const int dy = std::clamp(iy, y - 4, y + th + 3) - iy;
                const int n = std::max(std::abs(dx), std::abs(dy));
                double cost = std::hypot(dx, dy) + 0.05 * std::hypot(x + tw/2 - ix, y + th/2 - iy);
                if (n < 9 || cost >= best) continue;
                for (int i = 0; i <= n && cost < best; ++i) {
                    const int pi = (iy + dy * i / n) * W + ix + dx * i / n;
                    if (winner[pi] < 0) { cost = best; break; }
                    if (model_px(pi) && winner[pi] != lb.face_id) cost += 2;
                }
                if (cost >= best) continue;
                best = cost;
                bx = x; by = y; lx = ix + dx; ly = iy + dy;
            }
        if (!std::isfinite(best)) continue;
        reserve(bx, by, bx + tw - 1, by + th - 1);
        if (out_frame) out_frame->annotation_leaders.push_back({ix, iy, lx, ly});
        const int n = std::max(std::abs(lx - ix), std::abs(ly - iy));
        for (int i = 0; i <= n; ++i) {
            const int x = ix + (lx - ix) * i / n, y = iy + (ly - iy) * i / n;
            for (int j = std::max(0, y - 4); j <= std::min(H - 1, y + 4); ++j)
                for (int k = std::max(0, x - 4); k <= std::min(W - 1, x + 4); ++k)
                    winner[j * W + k] = -1;
        }
        draw_line(img, W, H, ix - 1, iy - 1, lx - 1, ly - 1, 20, 20, 20, 3);
        draw_line(img, W, H, ix, iy, lx, ly, lb.col[0], lb.col[1], lb.col[2], 1);
        fill_disc(img, W, H, ix, iy, radius, 20, 20, 20);
        fill_disc(img, W, H, ix, iy, radius - 1, lb.col[0], lb.col[1], lb.col[2]);
        plate(bx, by, tw, th);
        blit_text(img, W, H, bx + 4, by + 3, lb.text, 2, lb.col[0], lb.col[1], lb.col[2]);
    }
    // (b) ORIENTATION GIZMO bottom-left: the three world axes drawn through the SAME camera so
    //     the model can read which way is +X/+Y/+Z (and thus right/back/top). Fixed screen
    //     anchor; only the projected screen direction of each axis is used. Annotation only —
    //     suppressed for clean product shots.
    if (show_axes) {
        int ox = 40, oy = H - 36;
        const int axlen = 15;
        std::vector<std::pair<int, int>> letters;
        struct Ax { RV3 v; unsigned char c[3]; const char* n; };
        Ax axes[3] = {{{1,0,0},{220,80,80},"X"}, {{0,1,0},{95,185,95},"Y"}, {{0,0,1},{90,140,225},"Z"}};
        for (const Ax& a : axes) {
            double su = rdot(a.v, r), sv = rdot(a.v, u);   // axis dir in screen space
            const double len = std::hypot(su, sv);
            if (len < 0.15) continue;
            int ex = ox + (int)std::lround(su * axlen);
            int ey = oy - (int)std::lround(sv * axlen);
            draw_line(img, W, H, ox, oy, ex, ey, a.c[0], a.c[1], a.c[2], 2);
            const int x = ox + (int)std::lround(27 * su / len);
            const int y = oy - (int)std::lround(27 * sv / len);
            if (std::any_of(letters.begin(), letters.end(), [&](const auto& p) {
                    return std::abs(x - p.first) < 14 && std::abs(y - p.second) < 18;
                })) continue;
            letters.emplace_back(x, y);
            blit_text(img, W, H, x - 5, y - 7, a.n, 2, a.c[0], a.c[1], a.c[2]);
        }
        fill_disc(img, W, H, ox, oy, 3, 30, 30, 30);
    }

    if (show_title) {
        plate(2, 2, 12 * (int)title.size() + 6, 20);
        blit_text(img, W, H, 6, 5, title, 2, 235, 240, 248);
    }

    outImg.swap(img);
    return true;
}

// Back-compat single-view iso render to a PNG file (the legacy entry the agent vision-review uses).
// Thin wrapper over render_view_to_rgb so there is exactly ONE renderer.
bool render_iso_png(const std::vector<aicm::AicmBody>& bodies, const std::string& out_path,
                    const std::vector<RenderLabel>& labels = {},
                    int W = 512, int H = 400, bool annotate = true,
                    const unsigned char* background = nullptr) {
    std::vector<unsigned char> img;
    if (!render_view_to_rgb(bodies, labels, W, H, rnorm({1.0, 1.0, 0.8}), std::string(), img,
                            annotate, /*body_alpha=*/nullptr, /*frame_from=*/nullptr,
                            /*min_painted=*/-1, /*focus=*/nullptr, /*out_frame=*/nullptr,
                            /*perspective_camera=*/nullptr, background))
        return false;
    std::string png = encode_png_rgb(W, H, img);
    std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(png.data(), (std::streamsize)png.size());
    return (bool)f;
}

// Format "<W> X <D> X <H> MM" from a bbox for the preview header. Integer mm reads cleanly and the
// 5x7 font has no fraction glyphs to spare; sub-mm parts still show non-zero via a 0.x fallback.
inline std::string bbox_dims_label(const std::vector<aicm::AicmBody>& bodies) {
    RV3 lo{1e30, 1e30, 1e30}, hi{-1e30, -1e30, -1e30};
    bool any = false;
    for (const auto& b : bodies)
        for (size_t i = 0; i + 2 < b.pos.size(); i += 3) {
            lo.x = std::min(lo.x, (double)b.pos[i]);     hi.x = std::max(hi.x, (double)b.pos[i]);
            lo.y = std::min(lo.y, (double)b.pos[i + 1]); hi.y = std::max(hi.y, (double)b.pos[i + 1]);
            lo.z = std::min(lo.z, (double)b.pos[i + 2]); hi.z = std::max(hi.z, (double)b.pos[i + 2]);
            any = true;
        }
    if (!any) return std::string();
    auto fmt = [](double v) -> std::string {
        if (v >= 9.95) return std::to_string((long)std::lround(v));
        long tenths = (long)std::lround(v * 10.0);  // sub-cm: keep one decimal so it isn't "0"
        return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
    };
    return fmt(hi.x - lo.x) + " X " + fmt(hi.y - lo.y) + " X " + fmt(hi.z - lo.z) + " MM";
}

// Parse an optional render background: a 3-element [r,g,b] array in 0-255 (clamped, rounded).
// Anything else — null, absent, wrong length, non-numeric — means "keep the default grey", so
// a malformed value never costs the caller its render. Returns false when nothing was set.
bool parse_render_background(const nlohmann::json& spec, unsigned char out_rgb[3]) {
    if (!spec.is_array() || spec.size() < 3) return false;
    for (int i = 0; i < 3; ++i) {
        if (!spec[i].is_number()) return false;
        const double v = spec[i].get<double>();
        const long q = std::lround(v);
        out_rgb[i] = (unsigned char)(q < 0 ? 0 : (q > 255 ? 255 : q));
    }
    return true;
}

// A study is shared by the numerical report and subsequent rendered views.
// A solve can change at the same revision. Compare the exact requested spacing
// as well (formatting it as a string used to round distinct requests together).
struct CachedThickness {
    std::string doc_id;
    std::weak_ptr<const CompileResult> source;
    int index;
    double resolution;
    std::shared_ptr<const ThicknessStudy> study;
};
std::mutex thickness_mtx;
std::deque<CachedThickness> thickness_cache;

// Keep `study` for this solve. Call with thickness_mtx held.
void keep_thickness(CachedThickness entry) {
    // Tools measure every body of a part, and more than once.
    const auto budget = std::min<uint64_t>(512ull * 1024 * 1024, chudware::governor::budget_bytes() / 16);
    if (entry.study->bytes() > budget) return;
    thickness_cache.erase(std::remove_if(thickness_cache.begin(), thickness_cache.end(),
                                         [](const auto& e) { return e.source.expired(); }),
                          thickness_cache.end());
    thickness_cache.push_back(std::move(entry));
    const auto held = [] {  // documents can share a study
        std::set<const ThicknessStudy*> seen;
        uint64_t bytes = 0;
        for (const auto& e : thickness_cache)
            if (seen.insert(e.study.get()).second) bytes += e.study->bytes();
        return bytes;
    };
    while (held() > budget) thickness_cache.pop_front();
}

// The world meshes of the assembly drawn last. A contact sheet or a planned set of views asks
// for them about ten times. A result is replaced, never changed, so it identifies them.
struct PlacedMeshes {
    std::string doc_id;
    std::weak_ptr<const AssemblyResult> source;
    ::geom::DisplayQuality quality;
    std::map<std::string, Eigen::Vector3d> offsets;
    std::vector<aicm::AicmBody> bodies;
};
std::mutex placed_mtx;
std::shared_ptr<const PlacedMeshes> placed_meshes;
}  // namespace

namespace session_detail {

void release_placed_meshes(const std::string& doc_id) {
    std::lock_guard<std::mutex> g(placed_mtx);
    if (placed_meshes && placed_meshes->doc_id == doc_id) placed_meshes.reset();
}

void release_thickness_studies(const std::string& doc_id) {
    std::lock_guard<std::mutex> g(thickness_mtx);
    for (auto it = thickness_cache.begin(); it != thickness_cache.end();) {
        if (it->doc_id == doc_id || it->source.expired()) it = thickness_cache.erase(it);
        else ++it;
    }
}

std::shared_ptr<const ThicknessStudy> thickness_study(Session& s, const CompileResult& r,
                                                      int body_id, double resolution_mm) {
    const TopoDS_Shape& shape = eval_active_shape(r, s.doc_id, body_id);
    const int index = body_id >= 1 ? body_id : static_cast<int>(r.shapes.size());
    {
        std::lock_guard<std::mutex> g(thickness_mtx);
        for (const auto& entry : thickness_cache)
            if (entry.index == index && entry.resolution == resolution_mm &&
                entry.doc_id == s.doc_id && entry.source.lock().get() == &r)
                return entry.study;
    }

    const std::string name =
        index >= 1 && index <= static_cast<int>(r.bodies_info.size())
            ? r.bodies_info[static_cast<std::size_t>(index - 1)].name
            : std::string();
    const float color[3] = {0.71f, 0.76f, 0.82f};
    // The display deflections: BRepMesh keeps the triangulation the viewport already built,
    // so measuring never re-meshes (or coarsens/refines) the shape the display shares.
    const ::geom::DisplayDeflections d = ::geom::display_deflections(s.display_quality, shape);
    // Rebuilding a missing display triangulation can change the next field mesh.
    if (s.measurements) s.measurements->field_mesh.reset();
    aicm::AicmBody base = ::geom::tessellate_body(shape, 1, name.empty() ? "Body1" : name,
                                                  color, d.lin, d.ang);

    // The same body in a copy of the document, as a trial fix opens, has the same study.
    const bool current = s.compiled.get() == &r;
    std::string source = [&] {
        const std::vector<uint8_t> packet = aicm::write_aicm({base});
        return chudware::util::sha256_hex(
            {reinterpret_cast<const char*>(packet.data()), packet.size()});
    }();
    if (current) {
        std::lock_guard<std::mutex> g(thickness_mtx);
        for (const auto& entry : thickness_cache)
            if (entry.resolution == resolution_mm && entry.study->source == source) {
                const auto study = entry.study;
                measurements_for_solve(s).has_thickness = true;
                keep_thickness({s.doc_id, s.compiled, index, resolution_mm, study});
                return study;
            }
    }

    chudware::geom::ThicknessMesh mesh0;
    mesh0.pos = std::move(base.pos).take();
    mesh0.idx = std::move(base.idx).take();
    const std::size_t nv = mesh0.n_verts(), nt = mesh0.n_tris();
    if (base.nrm.size() == mesh0.pos.size()) {
        mesh0.nrm = std::move(base.nrm).take();
    } else {
        mesh0.nrm.assign(3 * nv, 0.0f);
        for (std::size_t t = 0; t < nt; ++t) {
            const uint32_t* v = &mesh0.idx[3 * t];
            float e1[3], e2[3];
            for (int k = 0; k < 3; ++k) {
                e1[k] = mesh0.pos[3 * v[1] + k] - mesh0.pos[3 * v[0] + k];
                e2[k] = mesh0.pos[3 * v[2] + k] - mesh0.pos[3 * v[0] + k];
            }
            const float c[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
                                e1[0] * e2[1] - e1[1] * e2[0]};
            for (int j = 0; j < 3; ++j)
                for (int k = 0; k < 3; ++k) mesh0.nrm[3 * v[j] + k] += c[k];
        }
    }
    for (std::size_t i = 0; i < nv; ++i) {
        float* n = &mesh0.nrm[3 * i];
        const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 1e-12f)
            for (int k = 0; k < 3; ++k) n[k] /= len;
    }
    const auto no_face = static_cast<uint32_t>(base.faces.size());
    mesh0.tri_group.assign(nt, no_face);
    for (std::size_t fi = 0; fi < base.faces.size(); ++fi) {
        const aicm::FaceRec& fr = base.faces[fi];
        const std::size_t last = std::min<std::size_t>(std::size_t{fr.first_tri} + fr.tri_count, nt);
        for (std::size_t t = fr.first_tri; t < last; ++t)
            mesh0.tri_group[t] = static_cast<uint32_t>(fi);
    }

    double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
    for (std::size_t i = 0; i < nv; ++i)
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], static_cast<double>(mesh0.pos[3 * i + k]));
            hi[k] = std::max(hi[k], static_cast<double>(mesh0.pos[3 * i + k]));
        }
    const double diag = nv ? std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) +
                                       (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                                       (hi[2] - lo[2]) * (hi[2] - lo[2]))
                           : 1.0;
    auto study = std::make_shared<ThicknessStudy>();
    study->source = std::move(source);
    double h = 0.0;
    auto mesh = chudware::geom::refine_to_budget(std::move(mesh0), resolution_mm, h);
    study->spacing_mm = h;
    study->budget_limited = resolution_mm > 0.0 && h > resolution_mm * (1.0 + 1e-9);
    study->areas = chudware::geom::vertex_areas(mesh);

    chudware::geom::ThicknessOptions opt;
    opt.coverage_radius_mm = std::max(10.0 * h, 0.1 * diag);
    opt.coverage_tolerance_mm = 0.1 * h;
    study->field = chudware::geom::measure_wall_thickness(mesh.pos, mesh.nrm,
                                                          mesh.pos, mesh.nrm, opt);

    // The refined display body: same identity, edges and B-rep vertices; FaceRec runs
    // re-measured (refinement replaces each triangle by its children in place).
    aicm::AicmBody& body = study->body;
    body = base;
    body.pos = std::move(mesh.pos);
    body.nrm = std::move(mesh.nrm);
    body.idx = std::move(mesh.idx);
    body.faces.clear();
    study->tri_group = std::move(mesh.tri_group);
    const auto& groups = study->tri_group;
    for (std::size_t t = 0; t < groups.size();) {
        std::size_t e = t;
        while (e < groups.size() && groups[e] == groups[t]) ++e;
        if (groups[t] != no_face) {
            aicm::FaceRec fr = base.faces[groups[t]];
            fr.first_tri = static_cast<uint32_t>(t);
            fr.tri_count = static_cast<uint32_t>(e - t);
            body.faces.push_back(fr);
        }
        t = e;
    }

    if (current) {
        measurements_for_solve(s).has_thickness = true;
        std::lock_guard<std::mutex> g(thickness_mtx);
        keep_thickness({s.doc_id, s.compiled, index, resolution_mm, study});
    }
    return study;
}

// The measured thickness direction at sample i: from the measuring ball's centre to the
// opposing wall point that set it (null when unmeasured).
json wall_direction_json(const chudware::geom::ThicknessResult& f, std::size_t i) {
    const float* c = &f.center[3 * i];
    const float* q = &f.opposite[3 * i];
    const double d[3] = {q[0] - c[0], q[1] - c[1], q[2] - c[2]};
    const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    return len > 1e-12 ? json::array({d[0] / len, d[1] / len, d[2] / len}) : json(nullptr);
}

// Thin = red: v <= min_wall saturates red, the jet ramp runs backwards across
// (min_wall, max_mm], v >= max_mm is blue, unmeasured is neutral grey. Same stops as the
// viewport ramp (host/src/result_ramp.h) so an agent's picture reads like the GUI.
static void thickness_rgb(float v, double min_wall, double max_mm, float out[3]) {
    if (!std::isfinite(v)) {
        out[0] = out[1] = out[2] = 0.62f;
        return;
    }
    static const float kStops[5][4] = {{0.00f, 0.00f, 0.10f, 0.55f},
                                       {0.25f, 0.00f, 0.70f, 0.90f},
                                       {0.50f, 0.10f, 0.80f, 0.20f},
                                       {0.75f, 0.95f, 0.85f, 0.00f},
                                       {1.00f, 0.85f, 0.10f, 0.10f}};
    double t = (v - min_wall) / std::max(max_mm - min_wall, 1e-9);
    t = 1.0 - std::clamp(t, 0.0, 1.0);
    int k = 0;
    while (k < 3 && t > kStops[k + 1][0]) ++k;
    const double f = (t - kStops[k][0]) / (kStops[k + 1][0] - kStops[k][0]);
    for (int c = 0; c < 3; ++c)
        out[c] = static_cast<float>(kStops[k][c + 1] + (kStops[k + 1][c + 1] - kStops[k][c + 1]) * f);
}

// view.thickness {min_wall_mm, max_mm?, resolution?}: replace the drawn bodies with every
// solid's thickness-coloured refined mesh. Returns false (reason set) on a bad spec.
struct ThicknessView {
    double min_wall_mm = 0.0, max_mm = 0.0, resolution_mm = 0.0;
};
static bool parse_thickness_view(const json& view, std::optional<ThicknessView>& out,
                          std::string& reason) {
    out.reset();
    if (!view.is_object() || !view.contains("thickness") || view.at("thickness").is_null())
        return true;
    const json& spec = view.at("thickness");
    const auto number = [&](const char* key, double fallback, double& v) {
        if (!spec.contains(key) || spec.at(key).is_null()) {
            v = fallback;
            return true;
        }
        if (!spec.at(key).is_number()) return false;
        v = spec.at(key).get<double>();
        return std::isfinite(v);
    };
    ThicknessView tv;
    if (!spec.is_object() || !number("min_wall_mm", 0.0, tv.min_wall_mm) ||
        !(tv.min_wall_mm > 0.0)) {
        reason = "thickness.min_wall_mm must be a positive number (mm)";
        return false;
    }
    if (!number("max_mm", 3.0 * tv.min_wall_mm, tv.max_mm) || !(tv.max_mm > tv.min_wall_mm)) {
        reason = "thickness.max_mm must be a number greater than min_wall_mm";
        return false;
    }
    if (!number("resolution", 0.0, tv.resolution_mm) || tv.resolution_mm < 0.0) {
        reason = "thickness.resolution must be a non-negative number (mm)";
        return false;
    }
    out = tv;
    return true;
}

// Bodies + per-vertex colours for a thickness view, and the reply's `thickness` echo.
static void thickness_view_bodies(Session& s, const ThicknessView& tv,
                           std::vector<aicm::AicmBody>& bodies,
                           std::vector<std::vector<float>>& colors, json& echo) {
    if (s.is_assembly())
        throw OpError("invalid_op",
                      "thickness views measure part bodies; open the component to analyze it",
                      {{"reason", "assembly"}});
    const CompileResult& r = ensure_compiled(s);
    bodies.clear();
    colors.clear();
    double vmin = std::numeric_limits<double>::infinity(), spacing = 0.0;
    for (std::size_t i = 0; i < r.shapes.size(); ++i) {
        const auto study = thickness_study(s, r, static_cast<int>(i + 1), tv.resolution_mm);
        bodies.push_back(study->body);
        bodies.back().body_id = static_cast<uint32_t>(i + 1);
        const std::vector<float>& values = study->field.thickness;
        std::vector<float> rgb(3 * values.size());
        for (std::size_t v = 0; v < values.size(); ++v) {
            thickness_rgb(values[v], tv.min_wall_mm, tv.max_mm, &rgb[3 * v]);
            if (std::isfinite(values[v])) vmin = std::min(vmin, static_cast<double>(values[v]));
        }
        colors.push_back(std::move(rgb));
        spacing = std::max(spacing, study->spacing_mm);
    }
    echo = {{"min_wall_mm", tv.min_wall_mm}, {"max_mm", tv.max_mm},
            {"min_thickness_mm", std::isfinite(vmin) ? json(vmin) : json(nullptr)},
            {"spacing_mm", spacing}};
}

// Header legend in the 5x7 font's alphabet (it has no < > = glyphs).
static std::string thickness_header(const ThicknessView& tv) {
    const auto fmt = [](double v) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%g", v);
        return std::string(buf);
    };
    return "RED UNDER " + fmt(tv.min_wall_mm) + " BLUE OVER " + fmt(tv.max_mm) + " MM";
}

}  // namespace session_detail

// Routing must not silently omit an obstacle when tessellation fails.
chudware::harness::Scene doc_harness_scene(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    chudware::harness::Scene scene;
    const auto append = [&](const TopoDS_Shape& shape, int id,
                            const std::string& name, const std::string& component) {
        if (shape.IsNull()) return;
        TopExp_Explorer solids(shape, TopAbs_SOLID);
        if (!solids.More()) return;
        const float color[3] = {0.62f, 0.70f, 0.82f};
        const auto deflection = ::geom::display_deflections(s.display_quality, shape);
        auto mesh = ::geom::tessellate_body(shape, static_cast<uint32_t>(id), name,
                                            color, deflection.lin, deflection.ang);
        if (mesh.idx.empty() || mesh.pos.empty())
            throw OpError("geometry_unavailable", "Could not tessellate a harness obstacle",
                          {{"body_id", id}, {"name", name}});
        chudware::harness::SceneBody body;
        body.id = id;
        body.name = name;
        body.component = component;
        body.pos.assign(mesh.pos.vec().begin(), mesh.pos.vec().end());
        body.idx.assign(mesh.idx.vec().begin(), mesh.idx.vec().end());
        scene.bodies.push_back(std::move(body));
    };
    if (s.is_assembly()) {
        ensure_assembly_current(s);
        if (s.asm_result)
            for (const AsmBodyOut& body : s.asm_result->bodies)
                append(placed_world_shape(body, std::nullopt), body.body_id,
                       body.name, body.component_id);
    } else {
        const CompileResult& result = ensure_compiled(s);
        for (std::size_t i = 0; i < result.shapes.size(); ++i) {
            const std::string name = i < result.bodies_info.size()
                ? result.bodies_info[i].name : "Body" + std::to_string(i + 1);
            append(result.shapes[i], static_cast<int>(i + 1), name, name);
        }
    }
    return scene;
}

// A rigidly placed world shape shares its TShape with every instance. Meshing it
// would write placement-dependent triangulations back into the component cache.
// `place` is the move that the caller still has to apply to the returned mesh.
static aicm::AicmBody assembly_render_body(const Session& s, const AsmBodyOut& body,
                                           const std::optional<Eigen::Vector3d>& offset,
                                           bool current, gp_Trsf& place) {
    const gp_Trsf t = placed_world_trsf(body, offset) *
                      body.shape_local.Location().Transformation();
    const bool rigid = std::abs(t.ScaleFactor() - 1.0) < 1e-12 && !t.IsNegative();
    aicm::AicmBody mesh;
    const auto chunk = s.asm_display_chunks.find(body.component_id);
    if (rigid && current && chunk != s.asm_display_chunks.end() && chunk->second.local_mesh &&
        chunk->second.quality == s.display_quality &&
        chunk->second.body_index < s.asm_result->bodies.size() &&
        &s.asm_result->bodies[chunk->second.body_index] == &body) {
        mesh = *chunk->second.local_mesh;
    } else if (rigid) {
        // A filtered preview can precede the first display publication. Share its
        // per-child meshes without building or publishing the omitted components.
        mesh = *assembly_local_mesh(body, s.display_quality);
    } else {
        // Mirrors and scales need world geometry.
        TopoDS_Shape shape = placed_world_shape(body, offset);
        if (shape.IsPartner(body.shape_local))
            shape = BRepBuilderAPI_Copy(shape, Standard_False, Standard_True).Shape();
        const auto d = ::geom::display_deflections(s.display_quality, shape);
        mesh = ::geom::tessellate_body(shape, 0, {}, body.color.data(), d.lin, d.ang);
    }
    // The display and the requested render may have independent explode offsets.
    place = rigid ? t : gp_Trsf();
    mesh.body_id = static_cast<uint32_t>(body.body_id);
    mesh.name = body.name;
    std::copy(body.color.begin(), body.color.end(), mesh.color);
    mesh.metallic = body.metallic;
    mesh.roughness = body.roughness;
    mesh.appearance_regions = body.appearance_regions;
    return mesh;
}

// Tessellate the surviving solids of `s` into AICM bodies (the caller holds the document lock).
static std::vector<aicm::AicmBody> tessellate_session_bodies(Session& s,
                                                             bool view_explode = false,
                                                             const json& options = nullptr) {
    std::vector<aicm::AicmBody> bodies;
    // A caller may restrict a single preview to the assembly bodies from its display
    // snapshot. Never apply the display mask to shared meshes, evaluation or export.
    std::set<uint32_t> requested;
    const bool filtered = options.contains("body_ids");
    if (filtered) {
        const json& ids = options.at("body_ids");
        if (!s.is_assembly() || !ids.is_array() || ids.empty())
            throw OpError("invalid_op", "body_ids requires a non-empty list of assembly body IDs");
        if (options.contains("body_revision") && options.at("body_revision") != s.revision)
            throw OpError("stale_revision", "Assembly changed while selecting render bodies");
        for (const json& id : ids) {
            if (!id.is_number_integer() || id <= 0 || id > std::numeric_limits<uint32_t>::max() ||
                !requested.insert(id.get<uint32_t>()).second)
                throw OpError("invalid_op", "body_ids requires distinct positive assembly body IDs");
        }
    }
    // Assembly docs resolve their geometry through compile_assembly (loaded components +
    // solved mate poses), NOT compile_document — so tessellate the world-placed component
    // bodies off the cached AssemblyResult. Without this branch every assembly tessellates
    // to nothing (compile_document sees no features), which broke CFD/render on assemblies.
    // No explode offset by default: consumers (CFD, eval) want the assembled configuration.
    // The renders pass view_explode and show the full explode view while render_explode is on.
    if (s.is_assembly()) {
        ensure_assembly_current(s);
        const AssemblyResult* ares = s.asm_result.get();
        const auto current = [&] {
            return ares && s.asm_display_chunks_source.get() == ares &&
                   s.asm_display.source.lock().get() == ares &&
                   s.asm_display.revision == s.revision && s.asm_display.quality == s.display_quality;
        };
        if (ares && !filtered && !current()) {
            try {
                write_aicm_assembly(s);
            } catch (...) {
                // Preserve per-body rendering when a complete display cannot be published.
            }
        }
        const bool reuse = current();
        const auto offsets = view_explode && s.render_explode
            ? session_explode_plan(s).offsets(1.0) : std::map<std::string, Eigen::Vector3d>();
        if (ares && !filtered) {
            std::lock_guard<std::mutex> g(placed_mtx);
            if (placed_meshes && placed_meshes->source.lock() == s.asm_result &&
                placed_meshes->quality == s.display_quality && placed_meshes->offsets == offsets)
                return placed_meshes->bodies;
        }
        std::vector<gp_Trsf> places;
        if (ares)
            for (const AsmBodyOut& body : ares->bodies) {
                if (filtered && !requested.count(body.body_id)) continue;
                try {
                    std::optional<Eigen::Vector3d> offset;
                    if (const auto it = offsets.find(body.component_id); it != offsets.end())
                        offset = it->second;
                    gp_Trsf place;
                    bodies.push_back(assembly_render_body(s, body, offset, reuse, place));
                    places.push_back(place);
                } catch (...) {
                }
            }
        if (filtered && bodies.size() != requested.size())
            throw OpError("invalid_op", "A requested assembly body is missing or cannot be rendered");
        // Each mesh gets its own points here, so this is most of the time for many instances.
        chudware::pool::shared().parallel_for(static_cast<int>(bodies.size()), [&](int i) {
            const auto k = static_cast<std::size_t>(i);
            if (places[k].Form() != gp_Identity) ::geom::transform_body_rigid(bodies[k], places[k]);
        });
        // A body that could not be meshed may succeed the next time.
        if (ares && !filtered && bodies.size() == ares->bodies.size()) {
            auto placed = std::make_shared<const PlacedMeshes>(
                PlacedMeshes{s.doc_id, s.asm_result, s.display_quality, offsets, bodies});
            std::lock_guard<std::mutex> g(placed_mtx);
            placed_meshes.swap(placed);
        }
        return bodies;
    }
    const CompileResult& r = ensure_compiled(s);
    uint32_t id = 1;
    const float color[3] = {0.62f, 0.70f, 0.82f};
    for (const auto& shp : r.shapes) {
        try {
            // Apply any set_appearance colour/material so the render path (doc_render_png /
            // doc_render_view / CFD preview) matches the host's baked AICM. Default grey otherwise.
            float bcolor[3] = {color[0], color[1], color[2]};
            float bmetal = 0.0f, brough = 0.5f;
            apply_doc_appearance(s.doc, id, bcolor, bmetal, brough);
            const ::geom::DisplayDeflections d =
                ::geom::display_deflections(s.display_quality, shp);
            bodies.push_back(::geom::tessellate_body(shp, id, "b" + std::to_string(id), bcolor,
                                                     d.lin, d.ang, bmetal, brough));
            apply_doc_face_appearances(s.doc, id, shp, bodies.back());
            ++id;
        } catch (...) {
        }
    }
    return bodies;
}

// doc_render_diff support: turn one boolean-result shape (A∩B / A-B / B-A) into a renderable
// AICM body carrying an explicit diff colour. Returns false for a null/empty shape or a shape
// that tessellated to nothing (a fuzz sliver with no triangles is not worth drawing). Never
// throws — a boolean residue can be a degenerate compound that trips BRepMesh, and a diff
// render must degrade rather than take the RPC down.
static bool diff_body_from_shape(const TopoDS_Shape& shape, uint32_t body_id,
                                 const char* name, const float color[3],
                                 std::vector<aicm::AicmBody>& out) {
    if (shape.IsNull()) return false;
    try {
        aicm::AicmBody body = ::geom::tessellate_body(shape, body_id, name, color, 0.0, 0.0);
        if (body.idx.empty()) return false;
        out.push_back(std::move(body));
        return true;
    } catch (const Standard_Failure&) {
        return false;
    } catch (...) {
        return false;
    }
}

std::vector<aicm::AicmBody> doc_tessellate_bodies(const std::string& doc_id) {
    try {
        DocLock lk;
        Session& s = require_session(doc_id);
        return tessellate_session_bodies(s);
    } catch (...) {
        return {};
    }
}

// Named-face CALLOUTS (part docs only): label each principal face with the SAME word the model
// queries geometry by, so the vision reviewer can SEE and reference faces concretely (TOP/FRONT/
// RIGHT/...) instead of guessing at a grey blob. Fail-soft (returns whatever it resolved). Shared
// by doc_render_png and the new doc_render_view / contact-sheet entries so every preview is labelled
// identically.
static std::vector<RenderLabel> principal_face_labels(Session& s) {
    std::vector<RenderLabel> labels;
    if (s.is_assembly()) return labels;
    try {
        const CompileResult& r = ensure_compiled(s);
        if (r.shapes.empty()) return labels;
        const TopoDS_Shape& shp = r.shapes.back();
        struct Dir { const char* side; const char* label; RV3 nrm; unsigned char c[3]; };
        const Dir dirs[] = {
            {"top",    "TOP",    {0, 0, 1},  {90, 140, 225}},
            {"bottom", "BOTTOM", {0, 0, -1}, {70, 175, 185}},
            {"front",  "FRONT",  {0, -1, 0}, {215, 200, 70}},
            {"back",   "BACK",   {0, 1, 0},  {95, 185, 95}},
            {"right",  "RIGHT",  {1, 0, 0},  {220, 80, 80}},
            {"left",   "LEFT",   {-1, 0, 0}, {225, 140, 70}},
        };
        for (const Dir& dd : dirs) {
            chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(
                shp, json{{"of", "face"}, {"side", dd.side}});
            if (!qp.error.empty() || !qp.selectors.is_array() || qp.selectors.empty()) continue;
            const json& sel = qp.selectors.front();
            if (!sel.contains("centroid") || !sel.at("centroid").is_array() ||
                sel.at("centroid").size() < 3)
                continue;
            const json& ct = sel.at("centroid");
            RenderLabel L;
            L.anchor = {ct[0].get<double>(), ct[1].get<double>(), ct[2].get<double>()};
            L.face_id = sel.value("hint_index", -1) + 1;
            L.normal = dd.nrm;
            L.text = dd.label;
            L.col[0] = dd.c[0]; L.col[1] = dd.c[1]; L.col[2] = dd.c[2];
            labels.push_back(L);
        }
    } catch (...) {
    }
    return labels;
}

json doc_render_png(const std::string& doc_id, const std::string& out_path, bool annotate,
                    const nlohmann::json& background, bool direction_labels) {
    try {
        DocLock lk;
        Session& s = require_session(doc_id);
        std::vector<aicm::AicmBody> bodies = tessellate_session_bodies(s, true);
        if (bodies.empty()) return json{{"ok", false}, {"reason", "no bodies"}};
        // annotate=false → a CLEAN product shot: no face callouts, no orientation triad, no
        // orientation tint (so the true material colour shows). Used for parts-library thumbnails.
        std::vector<RenderLabel> labels;
        if (annotate && direction_labels) labels = principal_face_labels(s);
        unsigned char bg[3];
        const bool has_bg = parse_render_background(background, bg);
        bool ok = render_iso_png(bodies, out_path, labels, 512, 400, annotate,
                                 has_bg ? bg : nullptr);
        return json{{"ok", ok}, {"path", ok ? out_path : std::string()}};
    } catch (const OpError& e) {
        // Bug K8 (P2): a CLOSED/missing doc made require_session throw unknown_doc, which the
        // catch-all below flattened to an opaque "render exception" — so render_part read very
        // differently from add_features/measure/undo, which all return the structured
        // {ok:false, error, code:"unknown_doc"} envelope on a stale doc id. Surface the same
        // shape here so a closed-doc render is diagnosable (and the orchestrator can route it)
        // instead of looking like an internal renderer crash.
        return json{{"ok", false}, {"error", e.what()}, {"code", e.code}};
    } catch (...) {
        return json{{"ok", false}, {"reason", "render exception"}};
    }
}

// Render one requested view through the shared software rasterizer. Legacy named, azimuth/
// elevation, direction, size, and focus specs retain their orthographic auto-fit path. A
// `view.camera` object selects the authoritative perspective path: position, target, up, FOV, and
// near/far are validated without fallback or clamping, while width/height alone clamp to 64..4096.
//
// Legacy responses keep the orthographic `{center,right,up,dir,scale,cu,cv,...}` frame. Perspective
// responses identify `projection:"perspective"` and return position, forward/right/true-up,
// focal/principal-point, viewport, and clip range so WCS points can be reprojected exactly. They
// also echo the applied camera, capability, and locked document revision.
//
// The legacy object form accepts CLOSE-UP framing:
//   "width" / "height"   image size in pixels (default 512x400, clamped to 64..4096)
//   "focus": {"min":[x,y,z], "max":[x,y,z]} or {"center":[x,y,z], "radius":r}
//            "margin":0.15, "clip_near":false
// Exact cameras refuse `focus` because honoring both would silently reframe or clip the pose.
// `annotate=false` drops orientation tint, face callouts, and the axis triad.
// `background` is an optional [r,g,b] (0-255) the frame is cleared to; omitted/null keeps the
// engine's flat 245 light grey, so every existing caller renders byte-identically.
// `view.section` = {"point":[3], "normal":[3], "ghost":true, "hatch":true} (object form, either
// camera kind) cuts the model at a half-space, keeping dot(p - point, normal) <= 0: closed-solid
// cap (flat cut colour + 45° hatch), dark 2 px cut outline, and the removed half ghosted as a
// faint fill plus dashed B-rep edges. Echoed as `section`; absent/null renders legacy pixels.
json doc_render_view(const std::string& doc_id, const std::string& out_path,
                     const nlohmann::json& view, bool annotate,
                     const nlohmann::json& background, bool direction_labels) {
    try {
        DocLock lk;
        Session& s = require_session(doc_id);
        ResolvedView rv = resolve_view_spec(view);
        if (!rv.refusal_code.empty())
            return json{{"ok", false}, {"code", rv.refusal_code},
                        {"reason", rv.refusal_reason}, {"path", std::string()}};
        if (rv.camera && view.is_object() && view.contains("focus"))
            return json{{"ok", false}, {"code", "camera_focus_conflict"},
                        {"reason", "exact perspective camera cannot be combined with auto-fit focus"},
                        {"path", std::string()}};
        SectionSpec section;
        bool has_section = false;
        if (view.is_object() && view.contains("section")) {
            std::string section_reason;
            const int parsed = parse_section_spec(view.at("section"), section, section_reason);
            if (parsed < 0)
                return json{{"ok", false}, {"code", "section_invalid"},
                            {"reason", section_reason}, {"path", std::string()}};
            has_section = parsed > 0;
        }
        std::optional<ThicknessView> thickness;
        {
            std::string thickness_reason;
            if (!parse_thickness_view(view, thickness, thickness_reason))
                return json{{"ok", false}, {"code", "thickness_invalid"},
                            {"reason", thickness_reason}, {"path", std::string()}};
        }

        int W = 512, H = 400;
        json requested_W = W, requested_H = H;
        bool image_size_clamped = false;
        if (view.is_object() && rv.camera) {
            const json& camera = view.at("camera");
            auto read_dimension = [&](const char* key, const char* alias, int fallback,
                                      json& requested, int& applied) -> bool {
                const json* value = nullptr;
                if (camera.contains(key)) value = &camera.at(key);
                else if (camera.contains(alias)) value = &camera.at(alias);
                else if (view.contains(key)) value = &view.at(key);
                if (!value) {
                    requested = fallback;
                    applied = fallback;
                    return true;
                }
                if (!value->is_number_integer()) return false;
                requested = *value;
                if (value->is_number_unsigned()) {
                    const unsigned long long raw = value->get<unsigned long long>();
                    applied = raw > 4096 ? 4096 : (raw < 64 ? 64 : static_cast<int>(raw));
                } else {
                    const long long raw = value->get<long long>();
                    applied = raw < 64 ? 64 : (raw > 4096 ? 4096 : static_cast<int>(raw));
                }
                return true;
            };
            if (!read_dimension("width", "image_width_px", 512, requested_W, W) ||
                !read_dimension("height", "image_height_px", 400, requested_H, H))
                return json{{"ok", false}, {"code", "camera_image_size_invalid"},
                            {"reason", "camera image width and height must be integers"},
                            {"path", std::string()}};
            image_size_clamped = requested_W != W || requested_H != H;
        } else if (view.is_object()) {
            auto clampi = [](int v, int lo2, int hi2) {
                return std::max(lo2, std::min(v, hi2));
            };
            W = clampi(view.value("width", 512), 64, 4096);
            H = clampi(view.value("height", 400), 64, 4096);
            requested_W = W;
            requested_H = H;
        }

        std::vector<aicm::AicmBody> bodies;
        std::vector<std::vector<float>> thickness_colors;
        json thickness_echo;
        if (thickness && view.contains("body_ids"))
            throw OpError("invalid_op", "body_ids cannot be combined with thickness");
        if (thickness)
            thickness_view_bodies(s, *thickness, bodies, thickness_colors, thickness_echo);
        else
            bodies = tessellate_session_bodies(s, true, view);
        if (bodies.empty()) return json{{"ok", false}, {"reason", "no bodies"}};
        std::string dims = bbox_dims_label(bodies);
        RenderFocus fbox;
        bool has_focus = false;
        if (view.is_object() && !rv.camera) {
            const auto it = view.find("focus");
            if (it != view.end() && it->is_object()) {
                const json& f = *it;
                auto vec3 = [](const json& a, RV3& out) -> bool {
                    if (!a.is_array() || a.size() < 3) return false;
                    for (int i = 0; i < 3; ++i)
                        if (!a[i].is_number()) return false;
                    out = RV3{a[0].get<double>(), a[1].get<double>(), a[2].get<double>()};
                    return true;
                };
                RV3 lo{0, 0, 0}, hi{0, 0, 0}, ctr{0, 0, 0};
                if (f.contains("min") && f.contains("max") && vec3(f.at("min"), lo)
                    && vec3(f.at("max"), hi)) {
                    has_focus = true;
                } else if (f.contains("center") && vec3(f.at("center"), ctr)) {
                    double rad = std::abs(f.value("radius", 0.0));
                    if (rad > 0) {
                        lo = RV3{ctr.x - rad, ctr.y - rad, ctr.z - rad};
                        hi = RV3{ctr.x + rad, ctr.y + rad, ctr.z + rad};
                        has_focus = true;
                    }
                }
                if (has_focus) {
                    fbox.lo = RV3{std::min(lo.x, hi.x), std::min(lo.y, hi.y),
                                  std::min(lo.z, hi.z)};
                    fbox.hi = RV3{std::max(lo.x, hi.x), std::max(lo.y, hi.y),
                                  std::max(lo.z, hi.z)};
                    fbox.margin = std::max(0.0, std::min(f.value("margin", 0.15), 4.0));
                    fbox.clip_near = f.value("clip_near", false);
                }
            }
        }

        std::string header = (rv.camera && !annotate) ? std::string() : rv.name;
        if (has_focus) {
            auto fmt1 = [](double v) -> std::string {
                if (v >= 9.95) return std::to_string((long)std::lround(v));
                long tenths = (long)std::lround(v * 10.0);
                return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
            };
            header += "  FOCUS " + fmt1(fbox.hi.x - fbox.lo.x) + " X "
                      + fmt1(fbox.hi.y - fbox.lo.y) + " X "
                      + fmt1(fbox.hi.z - fbox.lo.z) + " MM";
            if (fbox.clip_near) header += "  CUTAWAY";
        } else if (!header.empty() && thickness) {
            header += "  " + thickness_header(*thickness);
        } else if (!header.empty() && !dims.empty() &&
                   (!view.is_object() || view.value("show_dimensions", true))) {
            header += "  " + dims;
        }
        if (has_section && !header.empty()) header += "  SECTION";
        std::vector<RenderLabel> labels;
        if (annotate && direction_labels) labels = principal_face_labels(s);
        std::vector<unsigned char> img;
        RenderFrame frame;
        const PerspectiveCamera* camera = rv.camera ? &*rv.camera : nullptr;
        const int min_painted = (has_focus || camera) ? 1 : -1;
        unsigned char bg[3];
        const bool has_bg = parse_render_background(background, bg);
        // Only unlabelled, auto-fit orthographic previews opt in. Keep annotated
        // pixels, close-ups and scientific views on their native pixel grid.
        auto small_dimension = [&](const char* key) {
            const auto it = view.find(key);
            return it == view.end() || (it->is_number_integer() && *it > 0 && *it <= 1024);
        };
        const bool clean_ortho = !annotate && rv.name.empty() && !camera && !view.contains("focus") &&
            !view.contains("section") && !view.contains("thickness");
        const bool supersample = clean_ortho && view.contains("supersample") &&
            view.at("supersample") == true && small_dimension("width") && small_dimension("height");
        const bool relief = clean_ortho && view.contains("relief_edges") && view.at("relief_edges") == true;
        const int factor = supersample ? 2 : 1;
        RenderPixels pixels;
        const bool want_pixels = !supersample && view.is_object() && view.contains("pixels") &&
                                 view.at("pixels") == true;
        bool ok = render_view_to_rgb(bodies, labels, W * factor, H * factor, rv.dir, header, img,
                                     annotate, /*body_alpha=*/nullptr,
                                     /*frame_from=*/nullptr, min_painted,
                                     has_focus ? &fbox : nullptr, &frame, camera,
                                     has_bg ? bg : nullptr,
                                     has_section ? &section : nullptr,
                                     thickness ? &thickness_colors : nullptr,
                                     relief ? factor : 0, want_pixels ? &pixels : nullptr);
        if (supersample && frame.W > 0) {
            frame.W = W;
            frame.H = H;
            frame.scale *= 0.5;
        }
        if (ok && supersample) {
            // Reduce in place. Forward writes stay behind the unread 2x2 RGB blocks.
            const int stride = 2 * W * 3;
            size_t dst = 0;
            for (int y = 0; y < H; ++y) {
                const auto* top = img.data() + 2 * y * stride;
                const auto* bottom = top + stride;
                for (int x = 0; x < stride; x += 6)
                    for (int c = x; c < x + 3; ++c)
                        img[dst++] = static_cast<unsigned char>(
                            (top[c] + top[c + 3] + bottom[c] + bottom[c + 3] + 2) / 4);
            }
            img.resize(dst);
        }
        if (ok) {
            std::string png = encode_png_rgb(W, H, img);
            std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
            ok = (bool)f && (f.write(png.data(), (std::streamsize)png.size()), (bool)f);
        }
        json out{{"ok", ok}, {"path", ok ? out_path : std::string()},
                 {"view", rv.name}, {"dims", dims},
                 {"dir", json::array({rv.dir.x, rv.dir.y, rv.dir.z})}};
        if (ok && want_pixels) {
            const std::string path = out_path + ".pixels";
            std::ofstream f(path, std::ios::binary | std::ios::trunc);
            const auto put = [&](const auto& values) {
                f.write(reinterpret_cast<const char*>(values.data()),
                        static_cast<std::streamsize>(values.size() * sizeof(values[0])));
            };
            if (f) {
                put(pixels.depth);
                put(pixels.face);
                put(pixels.cap);
            }
            f.close();
            if (f) out["pixels"] = json{{"path", path}, {"faces", pixels.faces}};
        }
        if (has_section) out["section"] = section_spec_json(section);
        if (thickness) out["thickness"] = thickness_echo;
        if (view.contains("body_ids")) out["body_ids"] = view.at("body_ids");
        if (frame.W > 0 && camera) {
            const double tan_half_fov = std::tan(
                camera->vertical_fov_deg * 3.14159265358979323846 / 360.0);
            out["frame"] = json{
                {"projection", "perspective"},
                {"position", json::array({camera->position.x, camera->position.y,
                                           camera->position.z})},
                {"right", json::array({frame.r.x, frame.r.y, frame.r.z})},
                {"up", json::array({frame.u.x, frame.u.y, frame.u.z})},
                {"forward", json::array({camera->forward.x, camera->forward.y,
                                          camera->forward.z})},
                {"vertical_fov_deg", camera->vertical_fov_deg},
                {"tan_half_vertical_fov", tan_half_fov},
                {"focal_length_px", frame.scale},
                {"principal_x_px", W / 2.0}, {"principal_y_px", H / 2.0},
                {"near", camera->near_plane}, {"far", camera->far_plane},
                {"width", W}, {"height", H}};
        } else if (frame.W > 0) {
            out["frame"] = json{
                {"center", json::array({frame.center.x, frame.center.y, frame.center.z})},
                {"right", json::array({frame.r.x, frame.r.y, frame.r.z})},
                {"up", json::array({frame.u.x, frame.u.y, frame.u.z})},
                {"dir", json::array({frame.d.x, frame.d.y, frame.d.z})},
                {"scale", frame.scale}, {"cu", frame.cu}, {"cv", frame.cv},
                {"width", frame.W}, {"height", frame.H},
                {"clip_depth", frame.clipped ? frame.clip_depth : 0.0},
                {"focused", has_focus}, {"clip_near", frame.clipped}};
        }
        if (ok && !frame.section_hatches.empty())
            out["frame"]["section_hatches"] = frame.section_hatches;
        if (ok && !frame.annotation_rects.empty()) {
            out["frame"]["annotation_rects"] = frame.annotation_rects;
            out["frame"]["annotation_leaders"] = frame.annotation_leaders;
        }
        if (ok && camera) {
            out["capability"] = "doc_render_view.camera_pose.v1";
            out["camera"] = json{
                {"position", json::array({camera->position.x, camera->position.y,
                                           camera->position.z})},
                {"target", json::array({camera->target.x, camera->target.y, camera->target.z})},
                {"up", json::array({camera->up.x, camera->up.y, camera->up.z})},
                {"vertical_fov_deg", camera->vertical_fov_deg},
                {"image_width_px", W}, {"image_height_px", H},
                {"near", camera->near_plane}, {"far", camera->far_plane}};
            out["revision"] = s.revision;
            out["image_size_clamped"] = image_size_clamped;
            if (image_size_clamped) {
                out["requested_image_width_px"] = requested_W;
                out["requested_image_height_px"] = requested_H;
            }
        }
        return out;
    } catch (const OpError& e) {
        return json{{"ok", false}, {"error", e.what()}, {"code", e.code}};
    } catch (const std::exception& e) {
        return json{{"ok", false}, {"reason", "render exception"}, {"error", e.what()}};
    } catch (...) {
        return json{{"ok", false}, {"reason", "render exception"}};
    }
}

namespace {

// Keep the renderer's triangle order, skip rule and double-precision shading so ties resolve
// identically. This is what a triangle that covers a pixel needs; MetricsBody has the rest.
struct MetricsTri {
    double lam[3];  // the renderer's per-vertex diffuse term (Gouraud)
    RV3 n;          // outward unit geometric normal
    int face;       // doc-wide face index, -1 for a raw mesh without a FaceRec
    uint8_t normal_bin;
};
struct MetricsFace {
    int body = 0;
    uint32_t face_id = 0;
    uint8_t surf_type = 0;
    uint32_t tri_count = 0;
    double area = 0;
    RV3 centroid{0, 0, 0};
    RV3 normal{0, 0, 0};
};
struct MetricsEdge {
    int body = 0;
    uint32_t edge_id = 0;
    uint8_t curve_type = 0;
    double length = 0;
    size_t first = 0;  // point, in MetricsBody::edge_xyz
    size_t count = 0;
};
// Most triangles of a finely meshed assembly cover no pixel of these small frames, so every
// camera reads all of them only to find that out. They are kept in short runs with their own
// packed copy of the vertices: a run fits in the cache, and one outside the frame is skipped.
constexpr size_t kMetricsRun = 1024;  // triangles
struct MetricsRun {
    size_t first_tri = 0, tri_count = 0;
    size_t first_vertex = 0, vertex_count = 0;
    float lo[3], hi[3];
};
struct MetricsBody {
    std::vector<MetricsRun> runs;
    std::vector<MetricsTri> tris;
    std::vector<std::array<uint16_t, 3>> corners;   // per triangle, into its run's vertices
    std::vector<int> face;                          // per triangle, as MetricsTri::face
    std::vector<float> plane[4];                    // per triangle: n, and n at its centroid
    std::vector<float> xyz[3];                      // per vertex of a run
    std::vector<float> edge_xyz[3];
};
struct MetricsScene {
    std::vector<MetricsBody> bodies;
    std::vector<MetricsFace> faces;
    std::vector<MetricsEdge> edges;
    double extent = 0;  // no coordinate is farther from zero; infinite turns every shortcut off
};

int icosahedral_bin(const RV3& n);

MetricsScene build_metrics_scene(const std::vector<aicm::AicmBody>& bodies) {
    MetricsScene scene;
    std::vector<size_t> face_bases, edge_bases;
    size_t face_count = 0, edge_count = 0;
    for (const auto& b : bodies) {
        face_bases.push_back(face_count);
        edge_bases.push_back(edge_count);
        face_count += b.faces.size();
        edge_count += b.edges.size();
    }
    scene.faces.resize(face_count);
    scene.edges.resize(edge_count);
    scene.bodies.resize(bodies.size());
    std::vector<double> extents(bodies.size(), 0.0);
    constexpr double kFar = std::numeric_limits<double>::infinity();
    const RV3 light = rnorm({0.4, 0.5, 1.0});
    chudware::pool::shared().parallel_for(static_cast<int>(bodies.size()), [&](int index) {
        const size_t bi = (size_t)index;
        const aicm::AicmBody& b = bodies[bi];
        MetricsBody& body = scene.bodies[bi];
        const size_t ntri = b.idx.size() / 3;
        const size_t nv = b.pos.size() / 3;
        const size_t face_base = face_bases[bi];
        body.tris.reserve(ntri);
        body.corners.reserve(ntri);
        body.face.reserve(ntri);
        for (auto& values : body.plane) values.reserve(ntri);
        for (float v : b.pos)
            extents[bi] = std::max(extents[bi], std::isfinite(v) ? std::abs((double)v) : kFar);
        std::vector<int> face_of_tri(ntri, -1);
        for (size_t fi = 0; fi < b.faces.size(); ++fi) {
            const aicm::FaceRec& fr = b.faces[fi];
            MetricsFace& mf = scene.faces[face_base + fi];
            mf.body = (int)bi;
            mf.face_id = fr.face_id;
            mf.surf_type = fr.surf_type;
            mf.tri_count = fr.tri_count;
            const size_t last = std::min<size_t>((size_t)fr.first_tri + fr.tri_count, ntri);
            for (size_t tri = fr.first_tri; tri < last; ++tri)
                face_of_tri[tri] = (int)(face_base + fi);
        }
        // Where a vertex is in the run numbered `run_of_vertex`.
        std::vector<uint32_t> run_of_vertex(nv, 0);
        std::vector<uint16_t> place(nv, 0);
        auto place_in_run = [&](uint32_t v) {
            MetricsRun& run = body.runs.back();
            if (run_of_vertex[v] != body.runs.size()) {
                run_of_vertex[v] = (uint32_t)body.runs.size();
                place[v] = (uint16_t)run.vertex_count++;
                for (size_t k = 0; k < 3; ++k) {
                    const float x = b.pos[3 * (size_t)v + k];
                    body.xyz[k].push_back(x);
                    run.lo[k] = std::min(run.lo[k], x);
                    run.hi[k] = std::max(run.hi[k], x);
                }
            }
            return place[v];
        };
        const size_t nfaces = b.faces.size();
        std::vector<RV3> centroid_sum(nfaces, RV3{0, 0, 0}), normal_sum(nfaces, RV3{0, 0, 0});
        std::vector<RV3> vertex_sum(nfaces, RV3{0, 0, 0});
        std::vector<size_t> vertex_count(nfaces, 0);
        const bool smooth = b.nrm.size() == b.pos.size();
        for (size_t t = 0; t + 2 < b.idx.size(); t += 3) {
            const uint32_t i0 = b.idx[t], i1 = b.idx[t + 1], i2 = b.idx[t + 2];
            if (i0 >= nv || i1 >= nv || i2 >= nv) continue;
            const uint32_t vertex[3] = {i0, i1, i2};
            if (body.runs.empty() || body.runs.back().tri_count == kMetricsRun) {
                MetricsRun run;
                run.first_tri = body.tris.size();
                run.first_vertex = body.xyz[0].size();
                std::fill(run.lo, run.lo + 3, std::numeric_limits<float>::infinity());
                std::fill(run.hi, run.hi + 3, -std::numeric_limits<float>::infinity());
                body.runs.push_back(run);
            }
            ++body.runs.back().tri_count;
            std::array<uint16_t, 3> corner;
            for (size_t k = 0; k < 3; ++k) corner[k] = place_in_run(vertex[k]);
            body.corners.push_back(corner);
            MetricsTri mt;
            RV3 w[3];
            for (int k = 0; k < 3; ++k) {
                const size_t j = 3 * (size_t)vertex[k];
                w[k] = {b.pos[j], b.pos[j + 1], b.pos[j + 2]};
            }
            const RV3 cr = rcross(rsub(w[1], w[0]), rsub(w[2], w[0]));
            const RV3 fn = rnorm(cr);
            for (int k = 0; k < 3; ++k) {
                const size_t j = 3 * (size_t)vertex[k];
                const RV3 n = smooth ? rnorm(RV3{b.nrm[j], b.nrm[j + 1], b.nrm[j + 2]}) : fn;
                mt.lam[k] = 0.35 + 0.65 * std::max(0.0, std::abs(rdot(n, light)));
            }
            mt.n = outward_triangle_normal(b, i0, i1, i2, fn);
            const MetricsTri* before = body.tris.empty() ? nullptr : &body.tris.back();
            mt.normal_bin = before && before->n.x == mt.n.x && before->n.y == mt.n.y &&
                                    before->n.z == mt.n.z
                                ? before->normal_bin
                                : (uint8_t)icosahedral_bin(mt.n);
            const RV3 centroid{(w[0].x + w[1].x + w[2].x) / 3.0, (w[0].y + w[1].y + w[2].y) / 3.0,
                               (w[0].z + w[1].z + w[2].z) / 3.0};
            const double plane[4] = {mt.n.x, mt.n.y, mt.n.z, rdot(mt.n, centroid)};
            for (size_t k = 0; k < 4; ++k) body.plane[k].push_back((float)plane[k]);
            mt.face = face_of_tri[t / 3];
            if (mt.face >= 0) {
                const size_t lf = (size_t)mt.face - face_base;
                const double area = 0.5 * std::sqrt(rdot(cr, cr));
                scene.faces[(size_t)mt.face].area += area;
                for (int k = 0; k < 3; ++k) {
                    centroid_sum[lf].x += area * w[k].x / 3.0;
                    centroid_sum[lf].y += area * w[k].y / 3.0;
                    centroid_sum[lf].z += area * w[k].z / 3.0;
                    vertex_sum[lf].x += w[k].x;
                    vertex_sum[lf].y += w[k].y;
                    vertex_sum[lf].z += w[k].z;
                }
                vertex_count[lf] += 3;
                normal_sum[lf].x += area * mt.n.x;
                normal_sum[lf].y += area * mt.n.y;
                normal_sum[lf].z += area * mt.n.z;
            }
            body.face.push_back(mt.face);
            body.tris.push_back(mt);
        }
        for (size_t fi = 0; fi < nfaces; ++fi) {
            MetricsFace& mf = scene.faces[face_base + fi];
            if (mf.area > 0.0) {
                mf.centroid = {centroid_sum[fi].x / mf.area, centroid_sum[fi].y / mf.area,
                               centroid_sum[fi].z / mf.area};
            } else if (vertex_count[fi] > 0) {
                const double k = 1.0 / (double)vertex_count[fi];
                mf.centroid = {vertex_sum[fi].x * k, vertex_sum[fi].y * k, vertex_sum[fi].z * k};
            }
            // A closed or nearly closed surface (full cylinder, sphere) has no mean facing.
            const double len = std::sqrt(rdot(normal_sum[fi], normal_sum[fi]));
            if (mf.area > 0.0 && len > 1e-4 * mf.area)
                mf.normal = {normal_sum[fi].x / len, normal_sum[fi].y / len,
                             normal_sum[fi].z / len};
        }
        for (size_t ei = 0; ei < b.edges.size(); ++ei) {
            const aicm::EdgeRec& er = b.edges[ei];
            MetricsEdge& me = scene.edges[edge_bases[bi] + ei];
            me.body = (int)bi;
            me.edge_id = er.edge_id;
            me.curve_type = er.curve_type;
            me.first = body.edge_xyz[0].size();
            RV3 last{0, 0, 0};
            for (uint32_t k = 0; k < er.pt_count; ++k) {
                const size_t p = 3 * ((size_t)er.first_pt + k);
                if (p + 2 >= b.edge_pts.size()) break;
                const RV3 v{b.edge_pts[p], b.edge_pts[p + 1], b.edge_pts[p + 2]};
                if (me.count > 0) {
                    const RV3 dv = rsub(v, last);
                    me.length += std::sqrt(rdot(dv, dv));
                }
                for (size_t c = 0; c < 3; ++c) body.edge_xyz[c].push_back(b.edge_pts[p + c]);
                last = v;
                ++me.count;
            }
        }
    });
    for (double e : extents) scene.extent = std::max(scene.extent, e);
    return scene;
}

// Normal-diversity bins: the 20 faces of an icosahedron (face centres = dodecahedron vertices),
// rotated by a fixed Rx(7°) then Rz(13°) so the principal axes CAD faces favour never sit on a
// bin boundary (unrotated, each axis ties two bins).
const std::array<RV3, 20>& icosahedral_bins() {
    static const std::array<RV3, 20> bins = [] {
        const double phi = (1.0 + std::sqrt(5.0)) / 2.0, iphi = 1.0 / phi;
        std::array<RV3, 20> raw{};
        size_t n = 0;
        for (int sx : {-1, 1})
            for (int sy : {-1, 1})
                for (int sz : {-1, 1}) raw[n++] = RV3{(double)sx, (double)sy, (double)sz};
        for (int s1 : {-1, 1})
            for (int s2 : {-1, 1}) {
                raw[n++] = RV3{0.0, s1 * iphi, s2 * phi};
                raw[n++] = RV3{s1 * iphi, s2 * phi, 0.0};
                raw[n++] = RV3{s1 * phi, 0.0, s2 * iphi};
            }
        const double ax = 7.0 * 3.14159265358979323846 / 180.0;
        const double az = 13.0 * 3.14159265358979323846 / 180.0;
        std::array<RV3, 20> out{};
        for (size_t i = 0; i < raw.size(); ++i) {
            const RV3 v = rnorm(raw[i]);
            const RV3 x{v.x, std::cos(ax) * v.y - std::sin(ax) * v.z,
                        std::sin(ax) * v.y + std::cos(ax) * v.z};
            out[i] = RV3{std::cos(az) * x.x - std::sin(az) * x.y,
                         std::sin(az) * x.x + std::cos(az) * x.y, x.z};
        }
        return out;
    }();
    return bins;
}

int icosahedral_bin(const RV3& n) {
    const std::array<RV3, 20>& bins = icosahedral_bins();
    int best = 0;
    double best_dot = -1e300;
    for (int i = 0; i < 20; ++i) {
        const double d = rdot(n, bins[(size_t)i]);
        if (d > best_dot) { best_dot = d; best = i; }
    }
    return best;
}

double polygon_screen_area(const ViewProjection& vp, const ProjectedVertex* poly, size_t n) {
    if (n < 3) return 0.0;
    double twice = 0.0, x0, y0;
    vp.to_screen(poly[n - 1].pu, poly[n - 1].pv, poly[n - 1].pd, x0, y0);
    for (size_t k = 0; k < n; ++k) {
        double x1, y1;
        vp.to_screen(poly[k].pu, poly[k].pv, poly[k].pd, x1, y1);
        twice += x0 * y1 - x1 * y0;
        x0 = x1;
        y0 = y1;
    }
    return 0.5 * std::abs(twice);
}

// The order of polygon_screen_area's sum.
double projected_triangle_area(const ScreenPoint* p) {
    double twice = p[2].x * p[0].y - p[0].x * p[2].y;
    twice += p[0].x * p[1].y - p[1].x * p[0].y;
    twice += p[1].x * p[2].y - p[2].x * p[1].y;
    return 0.5 * std::abs(twice);
}

// ViewProjection::project and to_screen (perspective) for many points: plain arrays let the
// compiler do several at once. The screen position of a point behind the camera has no meaning.
void project_points(const ViewProjection& vp, const float* wx, const float* wy, const float* wz,
                    size_t count, double* pu, double* pv, double* pd, double* sx, double* sy) {
    const RV3 c = vp.c, r = vp.r, u = vp.u, a = vp.depth_axis;
    const double scale = vp.scale, half_w = vp.W / 2.0, half_h = vp.H / 2.0;
    for (size_t i = 0; i < count; ++i) {
        const double x = wx[i] - c.x, y = wy[i] - c.y, z = wz[i] - c.z;
        pu[i] = x * r.x + y * r.y + z * r.z;
        pv[i] = x * u.x + y * u.y + z * u.z;
        pd[i] = x * a.x + y * a.y + z * a.z;
    }
    for (size_t i = 0; i < count; ++i) {
        sx[i] = pu[i] * scale / pd[i] + half_w;
        sy[i] = half_h - pv[i] * scale / pd[i];
    }
}

// For the triangles of a run inside the frame: how far each stays from holding a pixel centre
// (not above zero: it may hold one, as pixel_bounds decides) and its area on the screen, zero
// when it faces away. Plain arrays again: hardly any triangle needs more than this.
void measure_small_triangles(const std::array<uint16_t, 3>* corners, const float* towards,
                             const double* sx, const double* sy, size_t count,
                             double* const (&at)[6], double* gap, double* area) {
    double *ax = at[0], *ay = at[1], *bx = at[2], *by = at[3], *cx = at[4], *cy = at[5];
    for (size_t i = 0; i < count; ++i) {
        const std::array<uint16_t, 3>& c = corners[i];
        ax[i] = sx[c[0]]; ay[i] = sy[c[0]];
        bx[i] = sx[c[1]]; by[i] = sy[c[1]];
        cx[i] = sx[c[2]]; cy[i] = sy[c[2]];
    }
    constexpr double eps = 1e-8, kWhole = 6755399441055744.0;  // adding it rounds to an integer
    for (size_t i = 0; i < count; ++i) {
        const double x0 = lesser(lesser(ax[i], bx[i]), cx[i]) - 0.5 - eps;
        const double x1 = greater(greater(ax[i], bx[i]), cx[i]) - 0.5 + eps;
        const double rounded = (x0 + kWhole) - kWhole;
        gap[i] = rounded + (rounded < x0 ? 1.0 : 0.0) - x1;
    }
    for (size_t i = 0; i < count; ++i) {
        const double y0 = lesser(lesser(ay[i], by[i]), cy[i]) - 0.5 - eps;
        const double y1 = greater(greater(ay[i], by[i]), cy[i]) - 0.5 + eps;
        const double rounded = (y0 + kWhole) - kWhole;
        gap[i] = greater(gap[i], rounded + (rounded < y0 ? 1.0 : 0.0) - y1);
    }
    // The order of projected_triangle_area.
    for (size_t i = 0; i < count; ++i) {
        double twice = cx[i] * ay[i] - ax[i] * cy[i];
        twice += ax[i] * by[i] - bx[i] * ay[i];
        twice += bx[i] * cy[i] - cx[i] * by[i];
        area[i] = 0.5 * std::abs(twice);
    }
    for (size_t i = 0; i < count; ++i) ax[i] = towards[i];
    for (size_t i = 0; i < count; ++i) area[i] = ax[i] > 0.0 ? area[i] : 0.0;
}

// The points of an edge, and of the piece from each to the next: its end, rounded as a clipped
// one, its length on the screen and the depth halfway. For a piece in the frame (inside_by not
// below zero) and no longer than a pixel, as most pieces of a curve are, also its one sample,
// halfway, and the nearest depth at which a surface leaves that visible.
struct EdgeOnScreen {
    std::vector<double> u, v, d, x, y, end_u, end_v, end_d, end_x, end_y, length, middle;
    std::vector<double> inside_by, half_x, half_y, seen_from;

    // One short loop for each result, with a plain count: the compiler does several at once.
    void measure(const ViewProjection& vp, const float* wx, const float* wy, const float* wz,
                 size_t count) {
        for (auto* values : {&u, &v, &d, &x, &y, &end_u, &end_v, &end_d, &end_x, &end_y, &length,
                             &middle, &inside_by, &half_x, &half_y, &seen_from})
            if (values->size() < count) values->resize(count);
        project_points(vp, wx, wy, wz, count, u.data(), v.data(), d.data(), x.data(), y.data());
        const size_t n = count - 1;
        const double scale = vp.scale, W = vp.W, H = vp.H, half_w = W / 2.0, half_h = H / 2.0;
        const double near_plane = vp.near_plane, far_plane = vp.far_plane;
        auto ends = [n](const double* from, double* end) {
            for (size_t k = 0; k < n; ++k) end[k] = from[k] + (from[k + 1] - from[k]);
        };
        ends(u.data(), end_u.data());
        ends(v.data(), end_v.data());
        ends(d.data(), end_d.data());
        const double *px = x.data(), *py = y.data(), *pd = d.data();
        const double *eu = end_u.data(), *ev = end_v.data(), *ed = end_d.data();
        double *ex = end_x.data(), *ey = end_y.data();
        for (size_t k = 0; k < n; ++k) ex[k] = eu[k] * scale / ed[k] + half_w;
        for (size_t k = 0; k < n; ++k) ey[k] = half_h - ev[k] * scale / ed[k];
        double *len = length.data(), *mid = middle.data(), *seen = seen_from.data();
        for (size_t k = 0; k < n; ++k)
            len[k] = std::sqrt((ex[k] - px[k]) * (ex[k] - px[k]) + (ey[k] - py[k]) * (ey[k] - py[k]));
        for (size_t k = 0; k < n; ++k) {
            const double near_end = 1.0 / pd[k], far_end = 1.0 / ed[k];
            mid[k] = 1.0 / (near_end + 0.5 * (far_end - near_end));
        }
        for (size_t k = 0; k < n; ++k)
            seen[k] = mid[k] - (0.005 * mid[k] + 2.0 * mid[k] / scale);
        double *in = inside_by.data(), *hx = half_x.data(), *hy = half_y.data();
        for (size_t k = 0; k < n; ++k)
            in[k] = lesser(lesser(pd[k], pd[k + 1]) - near_plane,
                           far_plane - greater(pd[k], pd[k + 1]));
        for (size_t k = 0; k < n; ++k)
            in[k] = lesser(in[k], lesser(lesser(px[k], ex[k]), W - greater(px[k], ex[k])));
        for (size_t k = 0; k < n; ++k)
            in[k] = lesser(in[k], lesser(lesser(py[k], ey[k]), H - greater(py[k], ey[k])));
        for (size_t k = 0; k < n; ++k) hx[k] = px[k] + 0.5 * (ex[k] - px[k]);
        for (size_t k = 0; k < n; ++k) hy[k] = py[k] + 0.5 * (ey[k] - py[k]);
    }
};

// Per-thread scratch, reused across the cameras a worker measures.
struct MetricsBuffers {
    static constexpr size_t kRunVertices = 3 * kMetricsRun;
    // The vertices of the run being drawn, in camera and screen coordinates.
    std::vector<double> u = std::vector<double>(kRunVertices), v = u, d = u, x = u, y = u;
    std::vector<unsigned char> inside = std::vector<unsigned char>(kRunVertices);
    std::vector<float> towards = std::vector<float>(kMetricsRun);
    // Of its triangles: the corners on the screen, the gap and the area.
    std::vector<double> tri_values = std::vector<double>(8 * kMetricsRun);
    EdgeOnScreen edge;                 // the one being measured
    std::vector<double> reach;         // the farthest depth in the 3x3 pixels around each
    // Reciprocal depth during rasterization, then linear depth for visible
    // pixels. The later passes always test winner before reading a pixel.
    std::vector<double> depth;
    std::vector<const MetricsTri*> winner;  // null = background
    std::vector<float> shade;          // winner's interpolated Gouraud diffuse term
    std::vector<unsigned char> cap;    // winner is a back face under an active section
    std::vector<long> vis_px;
    std::vector<double> vis_area, cos_sum, proj_px;
    std::vector<ProjectedVertex> polygon, scratch;
};

// Grazing pixels divide by |cos|; clamp at ~89° so one edge-on pixel cannot claim a huge area.
constexpr double kMetricsMinCos = 0.02;
constexpr double kMetricsBackgroundShade = 0.96;  // the renderer's 245/255 grey

double metrics_round(double v, double q) { return std::round(v * q) / q; }

// With `packed` the face rows and then the edge rows go there, five numbers each, and the
// answer has only their counts.
json measure_view_metrics(const MetricsScene& scene, const PerspectiveCamera& camera,
                          const SectionSpec* section, int W, int H, MetricsBuffers& buf,
                          std::vector<double>* packed = nullptr) {
    const ViewProjection vp = perspective_view_projection(camera, W, H);
    const size_t N = (size_t)W * H;
    const size_t nf = scene.faces.size();
    buf.depth.assign(N, -1e30);
    buf.winner.assign(N, nullptr);
    buf.shade.assign(N, 0.0f);
    if (section) buf.cap.resize(N);
    buf.vis_px.assign(nf, 0);
    buf.vis_area.assign(nf, 0.0);
    buf.cos_sum.assign(nf, 0.0);
    buf.proj_px.assign(nf, 0.0);
    CameraSection cut;
    if (section) cut = camera_section(vp, *section);
    const RV3 light = rnorm({0.4, 0.5, 1.0});

    // ---- raster: the renderer's projection, frustum clip, section clip and depth rule ----
    const int cap_bin = section ? icosahedral_bin(section->normal) : 0;
    const double tan_y = 0.5 * vp.H / vp.scale, tan_x = tan_y * vp.W / vp.H;
    // Far above what rounding can add to a coordinate, a distance or a facing.
    const double span = scene.extent + std::abs(vp.c.x) + std::abs(vp.c.y) + std::abs(vp.c.z);
    const double margin = 1e-9 * span * (1.0 + tan_x + tan_y);
    const float facing_margin = (float)(4e-6 * span);
    for (const MetricsBody& body : scene.bodies)
        for (const MetricsRun& run : body.runs) {
            // Where the box around the run lies: against each plane of the frame and the section.
            double least[7], most[7];
            std::fill(least, least + 7, 1e300);
            std::fill(most, most + 7, -1e300);
            for (int corner = 0; corner < 8; ++corner) {
                double u, v, d;
                vp.project(corner & 1 ? run.hi[0] : run.lo[0], corner & 2 ? run.hi[1] : run.lo[1],
                           corner & 4 ? run.hi[2] : run.lo[2], u, v, d);
                const double inside_by[7] = {d - vp.near_plane, vp.far_plane - d,
                                             u + d * tan_x,     d * tan_x - u,
                                             v + d * tan_y,     d * tan_y - v,
                                             section ? -cut.at(u, v, d) : 1e300};
                for (int k = 0; k < 7; ++k) {
                    least[k] = std::min(least[k], inside_by[k]);
                    most[k] = std::max(most[k], inside_by[k]);
                }
            }
            if (*std::min_element(most, most + 7) < -margin) continue;
            const bool in_frame = *std::min_element(least, least + 6) > margin;
            const bool in_section = least[6] > margin;

            const size_t nv = run.vertex_count;
            const float* wx = body.xyz[0].data() + run.first_vertex;
            const float* wy = body.xyz[1].data() + run.first_vertex;
            const float* wz = body.xyz[2].data() + run.first_vertex;
            double *pu = buf.u.data(), *pv = buf.v.data(), *pd = buf.d.data();
            double *sx = buf.x.data(), *sy = buf.y.data();
            project_points(vp, wx, wy, wz, nv, pu, pv, pd, sx, sy);
            if (!in_frame)
                for (size_t i = 0; i < nv; ++i)
                    buf.inside[i] = inside_frustum(vp, {pu[i], pv[i], pd[i], 0});
            const float *nx = body.plane[0].data() + run.first_tri,
                        *ny = body.plane[1].data() + run.first_tri,
                        *nz = body.plane[2].data() + run.first_tri,
                        *at = body.plane[3].data() + run.first_tri;
            const float cx = (float)vp.c.x, cy = (float)vp.c.y, cz = (float)vp.c.z;
            float* towards = buf.towards.data();
            for (size_t i = 0; i < run.tri_count; ++i)
                towards[i] = nx[i] * cx + ny[i] * cy + nz[i] * cz - at[i];

            auto draw = [&](size_t i) {
                const std::array<uint16_t, 3>& c = body.corners[run.first_tri + i];
                const int face = body.face[run.first_tri + i];
                const ScreenPoint pixel[3] = {
                    {sx[c[0]], sy[c[0]]}, {sx[c[1]], sy[c[1]]}, {sx[c[2]], sy[c[2]]}};
                auto is_away = [&] {
                    if (towards[i] > facing_margin) return false;
                    if (towards[i] < -facing_margin) return true;
                    const RV3 a{wx[c[0]], wy[c[0]], wz[c[0]]}, b{wx[c[1]], wy[c[1]], wz[c[1]]},
                        e{wx[c[2]], wy[c[2]], wz[c[2]]};
                    return faces_away(vp, body.tris[run.first_tri + i].n,
                                      {(a.x + b.x + e.x) / 3.0, (a.y + b.y + e.y) / 3.0,
                                       (a.z + b.z + e.z) / 3.0});
                };
                bool unclipped = in_frame || (buf.inside[c[0]] && buf.inside[c[1]] &&
                                              buf.inside[c[2]]);
                PixelBounds bounds;
                if (unclipped && in_section &&
                    !pixel_bounds(W, H, pixel[0], pixel[1], pixel[2], bounds)) {
                    if (face >= 0 && !is_away()) {
                        const double area = projected_triangle_area(pixel);
                        if (area > 0.0) buf.proj_px[(size_t)face] += area;
                    }
                    return;
                }
                const MetricsTri& t = body.tris[run.first_tri + i];
                ProjectedVertex p[3];
                for (int k = 0; k < 3; ++k) p[k] = {pu[c[k]], pv[c[k]], pd[c[k]], t.lam[k]};
                const bool away = is_away();
                const bool is_cap = section && away;
                auto raster = [&](const ProjectedVertex& a, const ProjectedVertex& b,
                                  const ProjectedVertex& e, const ScreenPoint* xy = nullptr) {
                    raster_projected_triangle(
                        vp, a, b, e, 1e30,
                        [&](size_t pi, double depth, double a0, double a1, double a2) {
                            if (depth > buf.depth[pi]) {
                                buf.depth[pi] = depth;
                                buf.winner[pi] = &t;
                                buf.shade[pi] = (float)(a0 * a.lam + a1 * b.lam + a2 * e.lam);
                                if (section) buf.cap[pi] = is_cap ? 1 : 0;
                            }
                        }, xy);
                };
                if (unclipped && !in_section) {
                    const double a = cut.at(p[0]), b = cut.at(p[1]), e = cut.at(p[2]);
                    if (a > 0.0 && b > 0.0 && e > 0.0) return;
                    unclipped = a <= 0.0 && b <= 0.0 && e <= 0.0;
                }
                double screen_area = 0.0;
                if (unclipped) {
                    raster(p[0], p[1], p[2], pixel);
                    if (!away && face >= 0) screen_area = projected_triangle_area(pixel);
                } else {
                    buf.polygon.assign(p, p + 3);
                    clip_to_frustum(vp, buf.polygon, buf.scratch);
                    if (section) {
                        clip_halfspace(buf.polygon, buf.scratch,
                                       [&](const ProjectedVertex& q) { return -cut.at(q); });
                        buf.polygon.swap(buf.scratch);
                    }
                    for (size_t k = 1; k + 1 < buf.polygon.size(); ++k)
                        raster(buf.polygon[0], buf.polygon[k], buf.polygon[k + 1]);
                    if (!away && face >= 0)
                        screen_area =
                            polygon_screen_area(vp, buf.polygon.data(), buf.polygon.size());
                }
                if (screen_area > 0.0) buf.proj_px[(size_t)face] += screen_area;
            };
            if (!in_frame || !in_section) {
                for (size_t i = 0; i < run.tri_count; ++i) draw(i);
                continue;
            }
            double* const values = buf.tri_values.data();
            double* const at_corner[6] = {values, values + kMetricsRun, values + 2 * kMetricsRun,
                                          values + 3 * kMetricsRun, values + 4 * kMetricsRun,
                                          values + 5 * kMetricsRun};
            double *gap = values + 6 * kMetricsRun, *area = values + 7 * kMetricsRun;
            measure_small_triangles(body.corners.data() + run.first_tri, towards, sx, sy,
                                    run.tri_count, at_corner, gap, area);
            const int* faces = body.face.data() + run.first_tri;
            for (size_t i = 0; i < run.tri_count;) {
                const int face = faces[i];
                double sum = face >= 0 ? buf.proj_px[(size_t)face] : 0.0;
                for (; i < run.tri_count && faces[i] == face && gap[i] > 0.0 &&
                       std::abs(towards[i]) > facing_margin; ++i)
                    sum += area[i];
                if (face >= 0) buf.proj_px[(size_t)face] = sum;
                if (i < run.tri_count && faces[i] == face) draw(i++);
            }
        }

    // ---- per-pixel pass: depth, face coverage/area/cos, caps, normal bins ----------------
    const double scale = vp.scale;
    const double half_w = W / 2.0, half_h = H / 2.0;
    const RV3 fwd = vp.depth_axis;
    const double cap_shade =
        section ? 0.35 + 0.65 * std::abs(rdot(section->normal, light)) : 0.0;
    long bg_px = 0, cap_px = 0;
    double zmin = 1e300, zmax = -1e300;
    std::array<long, 20> bins{};
    for (int py = 0; py < H; ++py)
        for (int px = 0; px < W; ++px) {
            const size_t pi = (size_t)py * W + px;
            if (!buf.winner[pi]) { ++bg_px; continue; }
            const MetricsTri& t = *buf.winner[pi];
            double z = 1.0 / buf.depth[pi];
            const double xc = (px + 0.5 - half_w) / scale, yc = (half_h - (py + 0.5)) / scale;
            if (section && buf.cap[pi]) {
                // The cap surface is the section plane itself, in front of the back face.
                const double denom = xc * cut.kr + yc * cut.ku + cut.kd;
                if (std::abs(denom) > 1e-12) {
                    const double zp = -cut.s0 / denom;
                    if (zp > 0.0 && zp < z) z = std::max(zp, vp.near_plane);
                }
                ++cap_px;
                ++bins[(size_t)cap_bin];
            } else {
                ++bins[(size_t)t.normal_bin];
                if (t.face >= 0) {
                    const RV3 ray{vp.r.x * xc + vp.u.x * yc + fwd.x,
                                  vp.r.y * xc + vp.u.y * yc + fwd.y,
                                  vp.r.z * xc + vp.u.z * yc + fwd.z};
                    const double rho = std::sqrt(rdot(ray, ray));
                    const double cosv = std::abs(rdot(t.n, ray)) / rho;
                    // Pixel footprint perpendicular to the ray at depth z, then onto the surface.
                    const double footprint = (z / scale) * (z / scale) / rho;
                    const size_t f = (size_t)t.face;
                    ++buf.vis_px[f];
                    buf.vis_area[f] += footprint / std::max(cosv, kMetricsMinCos);
                    buf.cos_sum[f] += cosv;
                }
            }
            buf.depth[pi] = z;
            zmin = std::min(zmin, z);
            zmax = std::max(zmax, z);
        }
    const long fg_px = (long)N - bg_px;
    const double depth_threshold =
        fg_px > 0 ? std::max(0.02 * (zmax - zmin), 1e-9 * std::abs(zmax)) : 0.0;

    long depth_edge_px = 0;
    for (int py = 0; py < H; ++py)
        for (int px = 0; px < W; ++px) {
            const size_t pi = (size_t)py * W + px;
            if (!buf.winner[pi]) continue;
            const int nx[4] = {px - 1, px + 1, px, px};
            const int ny[4] = {py, py, py - 1, py + 1};
            for (int k = 0; k < 4; ++k) {
                if (nx[k] < 0 || ny[k] < 0 || nx[k] >= W || ny[k] >= H) continue;
                const size_t qi = (size_t)ny[k] * W + nx[k];
                if (!buf.winner[qi] ||
                    std::abs(buf.depth[qi] - buf.depth[pi]) > depth_threshold) {
                    ++depth_edge_px;
                    break;
                }
            }
        }

    double normal_entropy = 0.0;
    if (fg_px > 0)
        for (long count : bins)
            if (count > 0) {
                const double pr = (double)count / (double)fg_px;
                normal_entropy -= pr * std::log2(pr);
            }

    size_t face_rows = 0, edge_rows = 0;
    json face_vis = json::array();
    for (size_t f = 0; f < nf; ++f) {
        if (!(buf.proj_px[f] > 0.0) && buf.vis_px[f] == 0) continue;
        const double mean_cos = buf.vis_px[f] > 0 ? buf.cos_sum[f] / buf.vis_px[f] : 0.0;
        const double area = metrics_round(buf.vis_area[f], 1e4);
        const double cosine = metrics_round(mean_cos, 1e4);
        const double projected = metrics_round(buf.proj_px[f], 1e3);
        ++face_rows;
        if (packed)
            packed->insert(packed->end(),
                           {(double)f, (double)buf.vis_px[f], area, cosine, projected});
        else
            face_vis.push_back(json::array({(long)f, buf.vis_px[f], area, cosine, projected}));
    }

    // A sample of an edge is visible when a pixel around it shows the background or a surface that
    // is not nearer. One pass over the frame leaves one comparison per sample.
    buf.reach.resize(2 * N);
    double *across = buf.reach.data() + N, *reach = buf.reach.data();
    constexpr double kFar = std::numeric_limits<double>::infinity();
    for (int py = 0; py < H; ++py) {
        double before = -kFar, here = -kFar;
        for (int px = -1; px < W; ++px) {
            const size_t next = (size_t)py * W + px + 1;
            const double after = px + 1 >= W ? -kFar : buf.winner[next] ? buf.depth[next] : kFar;
            if (px >= 0) across[(size_t)py * W + px] = std::max(std::max(before, here), after);
            before = here;
            here = after;
        }
    }
    for (int py = 0; py < H; ++py) {
        const double* mid = across + (size_t)py * W;
        const double* above = py > 0 ? mid - W : mid;
        const double* below = py + 1 < H ? mid + W : mid;
        for (int px = 0; px < W; ++px)
            reach[(size_t)py * W + px] = std::max(std::max(above[px], mid[px]), below[px]);
    }

    // ---- B-rep edge sampling: ~1 sample per screen px along each clipped polyline ---------
    struct Side { bool background; double shade; double depth; };
    auto side_at = [&](double sx, double sy) -> Side {
        const int ix = floor_to_int(sx), iy = floor_to_int(sy);
        if (ix < 0 || iy < 0 || ix >= W || iy >= H) return {true, kMetricsBackgroundShade, 0.0};
        const size_t qi = (size_t)iy * W + ix;
        if (!buf.winner[qi]) return {true, kMetricsBackgroundShade, 0.0};
        return {false, section && buf.cap[qi] ? cap_shade : (double)buf.shade[qi], buf.depth[qi]};
    };
    json edge_vis = json::array();
    for (size_t ei = 0; ei < scene.edges.size(); ++ei) {
        const MetricsEdge& e = scene.edges[ei];
        if (e.count < 2) continue;
        long in_frame = 0, visible = 0, silhouette = 0;
        double len_px = 0.0, contrast_sum = 0.0;
        const MetricsBody& body = scene.bodies[(size_t)e.body];
        buf.edge.measure(vp, body.edge_xyz[0].data() + e.first, body.edge_xyz[1].data() + e.first,
                         body.edge_xyz[2].data() + e.first, e.count);
        const EdgeOnScreen& on = buf.edge;
        const double *eu = on.u.data(), *ev = on.v.data(), *ed = on.d.data();
        const double *ex = on.x.data(), *ey = on.y.data();
        const double *fd = on.end_d.data(), *fx = on.end_x.data(), *fy = on.end_y.data();
        const double *len = on.length.data(), *mid = on.middle.data();
        const double *inside_by = on.inside_by.data(), *seen_from = on.seen_from.data();
        const double *half_x = on.half_x.data(), *half_y = on.half_y.data();
        auto see = [&](double sx, double sy, double tx, double ty, bool has_dir) {
            ++visible;
            if (!has_dir) return;
            const Side left = side_at(sx - 2.0 * ty, sy + 2.0 * tx);
            const Side right = side_at(sx + 2.0 * ty, sy - 2.0 * tx);
            contrast_sum += std::abs(left.shade - right.shade);
            if (left.background || right.background ||
                std::abs(left.depth - right.depth) > depth_threshold)
                ++silhouette;
        };
        auto sample = [&](double sx, double sy, double zs, double step, double tx, double ty,
                          bool has_dir) {
            const int ix = floor_to_int(sx), iy = floor_to_int(sy);
            if (ix < 0 || iy < 0 || ix >= W || iy >= H) return;
            ++in_frame;
            len_px += step;
            const double tol = 0.005 * zs + 2.0 * zs / scale;
            if (!(reach[(size_t)iy * W + ix] >= zs - tol)) return;
            see(sx, sy, tx, ty, has_dir);
        };
        for (size_t k = 0; k + 1 < e.count; ++k) {
            if (!section && inside_by[k] >= 0.0 && len[k] <= 1.0) {
                const double x = half_x[k], y = half_y[k];
                const int ix = (int)x, iy = (int)y;
                if (ix >= W || iy >= H) continue;
                ++in_frame;
                len_px += len[k];
                if (!(reach[(size_t)iy * W + ix] >= seen_from[k])) continue;
                const bool has_dir = len[k] > 1e-9;
                see(x, y, has_dir ? (fx[k] - ex[k]) / len[k] : 1.0,
                    has_dir ? (fy[k] - ey[k]) / len[k] : 0.0, has_dir);
                continue;
            }
            const double au = eu[k], av = ev[k], ad = ed[k];
            const double bu = eu[k + 1], bv = ev[k + 1], bd = ed[k + 1];
            double t0 = 0.0, t1 = 1.0;
            if (!clip_segment_param(ad - vp.near_plane, bd - vp.near_plane, t0, t1) ||
                !clip_segment_param(vp.far_plane - ad, vp.far_plane - bd, t0, t1))
                continue;
            if (section &&
                !clip_segment_param(-cut.at(au, av, ad), -cut.at(bu, bv, bd), t0, t1))
                continue;
            double cd0 = ad, x0 = ex[k], y0 = ey[k];
            double cd1 = fd[k], x1 = fx[k], y1 = fy[k];
            if (t0 != 0.0) {
                cd0 = ad + t0 * (bd - ad);
                vp.to_screen(au + t0 * (bu - au), av + t0 * (bv - av), cd0, x0, y0);
            }
            if (t1 != 1.0) {
                cd1 = ad + t1 * (bd - ad);
                vp.to_screen(au + t1 * (bu - au), av + t1 * (bv - av), cd1, x1, y1);
            }
            // Screen-space clip to the frame; reciprocal depth is affine in screen space.
            double s0 = 0.0, s1 = 1.0;
            if (!clip_segment_param(x0, x1, s0, s1) || !clip_segment_param(W - x0, W - x1, s0, s1) ||
                !clip_segment_param(y0, y1, s0, s1) || !clip_segment_param(H - y0, H - y1, s0, s1))
                continue;
            const double dx = x1 - x0, dy = y1 - y0;
            const double seg_len = t0 == 0.0 && t1 == 1.0 ? len[k] : std::sqrt(dx * dx + dy * dy);
            const double span = seg_len * (s1 - s0);
            const bool has_dir = seg_len > 1e-9;
            const double tx = has_dir ? dx / seg_len : 1.0, ty = has_dir ? dy / seg_len : 0.0;
            const int n = std::max(1, (int)std::ceil(span));
            const double step = span / n;
            const double inv0 = 1.0 / cd0, inv1 = 1.0 / cd1;
            for (int i = 0; i < n; ++i) {
                const double s = s0 + (i + 0.5) / n * (s1 - s0);
                sample(x0 + s * dx, y0 + s * dy, 1.0 / (inv0 + s * (inv1 - inv0)), step, tx, ty,
                       has_dir);
            }
        }
        if (in_frame == 0) continue;
        const double share = metrics_round((double)visible / in_frame, 1e4);
        const double length = metrics_round(len_px, 1e3);
        const double contrast = metrics_round(visible > 0 ? contrast_sum / visible : 0.0, 1e4);
        const double outline =
            metrics_round(visible > 0 ? (double)silhouette / visible : 0.0, 1e4);
        ++edge_rows;
        if (packed)
            packed->insert(packed->end(), {(double)ei, share, length, contrast, outline});
        else
            edge_vis.push_back(json::array({(long)ei, share, length, contrast, outline}));
    }

    const double principal_align =
        std::max({std::abs(fwd.x), std::abs(fwd.y), std::abs(fwd.z)});
    json rows = packed ? json{{"rows", json::array({face_rows, edge_rows})}}
                       : json{{"face_vis", std::move(face_vis)}, {"edge_vis", std::move(edge_vis)}};
    rows.update(json{
                {"bg_px", bg_px},
                {"cap_px", cap_px},
                {"depth_edge_px", depth_edge_px},
                {"normal_entropy", metrics_round(normal_entropy, 1e4)},
                {"principal_align", metrics_round(principal_align, 1e6)},
                {"fg_px", fg_px},
                {"section", section ? section_spec_json(*section) : json(nullptr)}});
    return rows;
}

}  // namespace

// doc_view_metrics: exact per-camera visibility measurements through the SAME display mesh,
// perspective projection, frustum/section clipping and depth rule as doc_render_view — the
// shot planner's measured input. See contracts/worker_rpc.md "doc_view_metrics".
json doc_view_metrics(const nlohmann::json& params) {
    const auto t_start = std::chrono::steady_clock::now();
    auto refuse = [](const std::string& code, const std::string& reason) {
        return json{{"ok", false}, {"code", code}, {"reason", reason}};
    };
    try {
        if (!params.is_object()) return refuse("params_invalid", "params must be an object");
        const auto doc_it = params.find("doc_id");
        if (doc_it == params.end() || !doc_it->is_string())
            return refuse("doc_id_invalid", "doc_id must be a string");
        const std::string doc_id = doc_it->get<std::string>();

        int size[2] = {192, 144};
        const char* size_keys[2] = {"width", "height"};
        for (int i = 0; i < 2; ++i) {
            const auto it = params.find(size_keys[i]);
            if (it == params.end() || it->is_null()) continue;
            if (!it->is_number_integer())
                return refuse("image_size_invalid", std::string(size_keys[i]) +
                                                        " must be an integer");
            const long long raw = it->is_number_unsigned()
                                      ? (long long)std::min<unsigned long long>(
                                            it->get<unsigned long long>(), 1024ULL)
                                      : it->get<long long>();
            size[i] = (int)std::max(32LL, std::min(raw, 1024LL));
        }
        const int W = size[0], H = size[1];

        const auto cams_it = params.find("cameras");
        if (cams_it == params.end() || !cams_it->is_array() || cams_it->empty())
            return refuse("cameras_invalid", "cameras must be a non-empty array of camera_pose.v1");
        const json& cams = *cams_it;
        constexpr size_t kMaxCameras = 4096;
        if (cams.size() > kMaxCameras)
            return refuse("cameras_too_many",
                          "at most " + std::to_string(kMaxCameras) + " cameras per call");
        std::vector<PerspectiveCamera> cameras;
        cameras.reserve(cams.size());
        for (size_t i = 0; i < cams.size(); ++i) {
            const ResolvedView rv = resolve_view_spec(json{{"camera", cams[i]}});
            if (!rv.refusal_code.empty() || !rv.camera) {
                json out = refuse(rv.refusal_code.empty() ? "camera_invalid" : rv.refusal_code,
                                  "cameras[" + std::to_string(i) + "]: " + rv.refusal_reason);
                out["camera_index"] = (long)i;
                return out;
            }
            cameras.push_back(*rv.camera);
        }

        std::string reason;
        SectionSpec default_section;
        bool has_default_section = false;
        if (params.contains("section")) {
            const int parsed = parse_section_spec(params.at("section"), default_section, reason);
            if (parsed < 0) return refuse("section_invalid", "section: " + reason);
            has_default_section = parsed > 0;
        }
        std::vector<SectionSpec> sections(cameras.size(), default_section);
        std::vector<char> sectioned(cameras.size(), has_default_section ? 1 : 0);
        if (params.contains("sections") && !params.at("sections").is_null()) {
            const json& per = params.at("sections");
            if (!per.is_array() || per.size() != cameras.size())
                return refuse("sections_invalid",
                              "sections must be an array the same length as cameras");
            for (size_t i = 0; i < per.size(); ++i) {
                SectionSpec spec;
                const int parsed = parse_section_spec(per[i], spec, reason);
                if (parsed < 0)
                    return refuse("section_invalid",
                                  "sections[" + std::to_string(i) + "]: " + reason);
                sectioned[i] = parsed > 0 ? 1 : 0;
                if (parsed > 0) sections[i] = spec;
            }
        }

        // Snapshot under the document lock: an edit can replace the live tessellation while measuring.
        MetricsScene scene;
        long revision = 0;
        {
            DocLock lk;
            Session& s = require_session(doc_id);
            revision = s.revision;
            scene = build_metrics_scene(tessellate_session_bodies(s, true, params));
        }
        if (std::all_of(scene.bodies.begin(), scene.bodies.end(),
                        [](const MetricsBody& body) { return body.tris.empty(); }))
            return refuse("no_geometry", "document has no tessellated geometry to measure");

        const std::string out_path = params.value("out_path", std::string());
        std::vector<std::vector<double>> packed(out_path.empty() ? 0 : cameras.size());
        std::vector<json> views(cameras.size());
        std::atomic<size_t> next{0};
        std::mutex error_mtx;
        std::exception_ptr error;
        size_t error_camera = 0;
        auto worker = [&](int) {
            MetricsBuffers buf;
            for (;;) {
                const size_t i = next.fetch_add(1);
                if (i >= cameras.size()) break;
                try {
                    views[i] = measure_view_metrics(scene, cameras[i],
                                                    sectioned[i] ? &sections[i] : nullptr, W, H,
                                                    buf, packed.empty() ? nullptr : &packed[i]);
                } catch (...) {
                    std::lock_guard<std::mutex> g(error_mtx);
                    if (!error) {
                        error = std::current_exception();
                        error_camera = i;
                    }
                }
            }
        };
        // Each worker owns its pixel and face arrays. Large frames on hosts
        // with many logical CPUs can otherwise spend gigabytes on scratch.
        const int wanted = (int)std::min<size_t>(
            chudware::governor::solver_threads(), cameras.size());
        const bool any_section = std::find(sectioned.begin(), sectioned.end(), 1) != sectioned.end();
        const uint64_t bytes_per_worker =
            MetricsBuffers::kRunVertices * (5 * sizeof(double) + 1) +
            kMetricsRun * (sizeof(float) + 8 * sizeof(double)) +
            uint64_t(W) * H * (3 * sizeof(double) + sizeof(void*) + sizeof(float) + any_section) +
            scene.faces.size() * (sizeof(long) + 3 * sizeof(double));
        const int threads = chudware::governor::plan_for(
            bytes_per_worker * wanted, "doc_view_metrics", wanted).workers;
        chudware::pool::shared().parallel_for(threads, worker);
        if (error) {
            try {
                std::rethrow_exception(error);
            } catch (const std::exception& e) {
                return refuse("metrics_failed",
                              "cameras[" + std::to_string(error_camera) + "]: " + e.what());
            } catch (...) {
                return refuse("metrics_failed",
                              "cameras[" + std::to_string(error_camera) + "]: view metrics exception");
            }
        }

        if (!out_path.empty()) {
            std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
            for (const std::vector<double>& rows : packed)
                f.write(reinterpret_cast<const char*>(rows.data()),
                        static_cast<std::streamsize>(rows.size() * sizeof(double)));
            f.close();
            if (!f) return refuse("write_failed", "cannot write " + out_path);
        }

        json faces = json::array();
        for (const MetricsFace& f : scene.faces)
            faces.push_back(json{
                {"body", f.body},
                {"face_id", f.face_id},
                {"surf_type", (int)f.surf_type},
                {"area_mm2", metrics_round(f.area, 1e4)},
                {"centroid", json::array({f.centroid.x, f.centroid.y, f.centroid.z})},
                {"normal", json::array({f.normal.x, f.normal.y, f.normal.z})},
                {"tri_count", f.tri_count}});
        json edges = json::array();
        for (const MetricsEdge& e : scene.edges)
            edges.push_back(json{{"body", e.body},
                                 {"edge_id", e.edge_id},
                                 {"curve_type", (int)e.curve_type},
                                 {"length_mm", metrics_round(e.length, 1e4)}});
        json views_json = json::array();
        for (json& v : views) views_json.push_back(std::move(v));
        const double timing_ms = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - t_start)
                                     .count();
        json out{{"ok", true},
                    {"revision", revision},
                    {"width", W},
                    {"height", H},
                    {"faces", std::move(faces)},
                    {"edges", std::move(edges)},
                    {"views", std::move(views_json)},
                    {"section", has_default_section ? section_spec_json(default_section)
                                                    : json(nullptr)},
                    {"timing_ms", metrics_round(timing_ms, 1e3)}};
        if (params.contains("body_ids")) out["body_ids"] = params.at("body_ids");
        return out;
    } catch (const OpError& e) {
        return json{{"ok", false}, {"error", e.what()}, {"code", e.code}, {"reason", e.what()}};
    } catch (const std::exception& e) {
        return refuse("metrics_failed", e.what());
    } catch (...) {
        return refuse("metrics_failed", "view metrics exception");
    }
}

// doc_render_contact_sheet (task 03): render SEVERAL views and tile them into one labelled PNG — the
// ideal multi-view self-check artifact. `views` is an array of specs (resolve_view_spec each);
// defaults to the six standard ortho views + iso when empty/omitted. Each tile carries its own
// header (view name + dims). Returns {ok, path, views:[names], cols, rows, tile:[w,h]}.
// `background` is an optional [r,g,b] (0-255) applied to every tile AND to the empty-tile
// fallback; the inter-tile gutters stay the fixed dark 30 grey that separates them.
json doc_render_contact_sheet(const std::string& doc_id, const std::string& out_path,
                              const nlohmann::json& views,
                              const nlohmann::json& background,
                              bool annotate, bool direction_labels) {
    try {
        DocLock lk;
        Session& s = require_session(doc_id);
        std::vector<aicm::AicmBody> bodies = tessellate_session_bodies(s, true);
        if (bodies.empty()) return json{{"ok", false}, {"reason", "no bodies"}};

        std::vector<nlohmann::json> specs;
        if (views.is_array() && !views.empty())
            for (const auto& v : views) specs.push_back(v);
        else
            for (const char* n : {"front", "right", "top", "iso"})
                specs.push_back(std::string(n));

        std::vector<RenderLabel> labels;
        if (annotate && direction_labels) labels = principal_face_labels(s);
        std::string dims = bbox_dims_label(bodies);
        const int TW = 384, TH = 300;  // per-tile size (contact-sheet tiles are a touch smaller)
        std::vector<std::string> names;
        unsigned char bg[3];
        const bool has_bg = parse_render_background(background, bg);
        struct Tile {
            ResolvedView view;
            std::optional<ThicknessView> thickness;
            std::vector<aicm::AicmBody> thickness_bodies;
            std::vector<std::vector<float>> thickness_colors;
        };
        std::vector<Tile> views_to_draw(specs.size());
        for (std::size_t i = 0; i < specs.size(); ++i) {
            Tile& tile = views_to_draw[i];
            tile.view = resolve_view_spec(specs[i]);
            names.push_back(tile.view.name);
            std::string thickness_reason;
            if (!parse_thickness_view(specs[i], tile.thickness, thickness_reason))
                return json{{"ok", false}, {"code", "thickness_invalid"},
                            {"reason", thickness_reason}};
            json thickness_echo;
            if (tile.thickness)
                thickness_view_bodies(s, *tile.thickness, tile.thickness_bodies,
                                      tile.thickness_colors, thickness_echo);
        }
        // The views only read the bodies, so they are drawn at the same time.
        std::vector<std::vector<unsigned char>> tiles(specs.size());
        chudware::pool::shared().parallel_for(static_cast<int>(specs.size()), [&](int index) {
            const Tile& tile = views_to_draw[static_cast<std::size_t>(index)];
            const ResolvedView& rv = tile.view;
            const std::optional<ThicknessView>& thickness = tile.thickness;
            std::string header =
                rv.name + (thickness ? "  " + thickness_header(*thickness)
                                     : (dims.empty() ? "" : "  " + dims));
            std::vector<unsigned char>& img = tiles[static_cast<std::size_t>(index)];
            if (!render_view_to_rgb(thickness ? tile.thickness_bodies : bodies, labels, TW, TH, rv.dir,
                                    header, img,
                                    annotate, /*body_alpha=*/nullptr,
                                    /*frame_from=*/nullptr, /*min_painted=*/-1,
                                    /*focus=*/nullptr, /*out_frame=*/nullptr,
                                    /*perspective_camera=*/nullptr,
                                    has_bg ? bg : nullptr, /*section=*/nullptr,
                                    thickness ? &tile.thickness_colors : nullptr)) {
                // blank tile rather than dropping the slot — in the caller's own background,
                // with a label that contrasts against it.
                img.resize((size_t)TW * TH * 3);
                for (size_t p = 0; p + 2 < img.size(); p += 3) {
                    img[p] = has_bg ? bg[0] : (unsigned char)245;
                    img[p + 1] = has_bg ? bg[1] : (unsigned char)245;
                    img[p + 2] = has_bg ? bg[2] : (unsigned char)245;
                }
                const bool dark_tile =
                    has_bg && (bg[0] * 299 + bg[1] * 587 + bg[2] * 114) / 1000 < 128;
                const unsigned char ink = dark_tile ? 220 : 60;
                blit_text(img, TW, TH, 6, 5, rv.name + " (EMPTY)", 2, ink, ink, ink);
            }
        });
        if (tiles.empty()) return json{{"ok", false}, {"reason", "no views"}};

        int n = (int)tiles.size();
        int cols = (int)std::ceil(std::sqrt((double)n));
        int rows = (cols > 0) ? (n + cols - 1) / cols : 1;
        const int GAP = 4;
        int SW = cols * TW + (cols - 1) * GAP;
        int SH = rows * TH + (rows - 1) * GAP;
        std::vector<unsigned char> sheet((size_t)SW * SH * 3, 30);  // dark gutters between tiles
        for (int i = 0; i < n; ++i) {
            int cx = (i % cols) * (TW + GAP);
            int cy = (i / cols) * (TH + GAP);
            const std::vector<unsigned char>& t = tiles[i];
            for (int y = 0; y < TH; ++y) {
                size_t dst = ((size_t)(cy + y) * SW + cx) * 3;
                size_t src = (size_t)y * TW * 3;
                std::memcpy(&sheet[dst], &t[src], (size_t)TW * 3);
            }
        }
        std::string png = encode_png_rgb(SW, SH, sheet);
        std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
        bool ok = (bool)f && (f.write(png.data(), (std::streamsize)png.size()), (bool)f);
        return json{{"ok", ok}, {"path", ok ? out_path : std::string()},
                    {"views", names}, {"cols", cols}, {"rows", rows},
                    {"tile", json::array({TW, TH})}};
    } catch (const OpError& e) {
        return json{{"ok", false}, {"error", e.what()}, {"code", e.code}};
    } catch (...) {
        return json{{"ok", false}, {"reason", "render exception"}};
    }
}

namespace {

// --- drawing_render_png: anti-aliased black-on-white rasterizer for an InkSheet --------

// Single-stroke vector font for drawing text (ISO 3098-like proportions). Units: cap
// height 10, x-height 7, descender -3; each glyph is strokes separated by ';' — either
// "x y x y ..." polylines or "@cx cy rx ry a0 a1" elliptical arcs (degrees, a0 → a1).
struct StrokeGlyph {
    double w = 0.0;
    std::vector<std::vector<std::array<double, 2>>> strokes;
};

const std::map<char32_t, StrokeGlyph>& stroke_font() {
    static const std::map<char32_t, StrokeGlyph> font = [] {
        struct Def { char32_t cp; double w; const char* s; };
        static const Def defs[] = {
            {' ', 3.6, ""},
            {'!', 0, "0 10 0 3; 0 0.3 0 0"},
            {'"', 2, "0 10 0 7; 2 10 2 7"},
            {'#', 6.5, "1.5 0 2.5 10; 4 0 5 10; 0 3.3 6 3.3; 0.5 6.7 6.5 6.7"},
            {'$', 6, "@3 7.5 2.8 2.5 30 270; @3 2.5 3 2.5 90 -150; 3 11 3 -1"},
            {'%', 7, "0 0 7 10; @1.5 8 1.5 2 0 360; @5.5 2 1.5 2 0 360"},
            {'&', 6.5, "@2.7 8.3 1.6 1.7 0 360; 1.6 7.1 6.5 0; 3.6 7 0.82 3.6; "
                       "@2.9 2.4 2.4 2.4 150 330; 4.98 1.2 6.3 3.2"},
            {'\'', 0, "0 10 0 7"},
            {'(', 1.5, "@3.5 5 3.5 6.5 125 235"},
            {')', 1.5, "@-2 5 3.5 6.5 55 -55"},
            {'*', 4, "2 9.5 2 5.5; 0.3 8.5 3.7 6.5; 0.3 6.5 3.7 8.5"},
            {'+', 6, "0 5 6 5; 3 2 3 8"},
            {',', 0.6, "0.6 0.6 0 -1.6"},
            {'-', 4, "0 4.5 4 4.5"},
            {'.', 0, "0 0 0 0.3"},
            {'/', 4, "0 -0.5 4 10.5"},
            {'0', 5.5, "@2.75 5 2.75 5 0 360"},
            {'1', 5.5, "1.25 8 3.25 10 3.25 0"},
            {'2', 5.5, "@2.75 7.25 2.75 2.75 160 -40; 4.857 5.482 0 0 5.5 0"},
            {'3', 5.5, "@2.75 7.6 2.4 2.4 150 -90; @2.75 2.6 2.75 2.6 90 -150"},
            {'4', 5.5, "4 0 4 10 0 3 5.5 3"},
            {'5', 5.5, "5 10 0.8 10 0.643 5.093; @2.75 3.1 2.75 3.1 140 -150"},
            {'6', 5.5, "@2.75 2.9 2.75 2.9 0 360; 0 2.9 0 4.8; @3.4 4.8 3.4 5.2 180 70"},
            {'7', 5.5, "0 10 5.5 10 1.8 0"},
            {'8', 5.5, "@2.75 7.6 2.4 2.4 0 360; @2.75 2.6 2.75 2.6 0 360"},
            {'9', 5.5, "@2.75 7.1 2.75 2.9 0 360; 5.5 7.1 5.5 5.2; @2.1 5.2 3.4 5.2 0 -110"},
            {':', 0, "0 7 0 6.7; 0 0.3 0 0"},
            {';', 0.6, "0.6 7 0.6 6.7; 0.6 0.6 0 -1.6"},
            {'<', 6, "6 9 0 5 6 1"},
            {'=', 6, "0 6.5 6 6.5; 0 3.5 6 3.5"},
            {'>', 6, "0 9 6 5 0 1"},
            {'?', 5.5, "@2.75 7.5 2.75 2.5 160 -60; 4.125 5.335 2.75 4 2.75 2.5; 2.75 0.3 2.75 0"},
            {'@', 9, "@4.5 5 1.8 2.2 0 360; 6.3 7.2 6.3 3.6; @7.4 3.6 1.1 1.1 180 360; "
                     "8.5 3.6 9 5; @4.5 5 4.5 5 0 300"},
            {'A', 6, "0 0 3 10 6 0; 1.05 3.5 4.95 3.5"},
            {'B', 6.5, "0 0 0 10 3.5 10; @3.5 7.5 2.5 2.5 90 -90; 0 5 4 5; "
                       "@4 2.5 2.5 2.5 90 -90; 4 0 0 0"},
            {'C', 6, "@3.2 5 3.2 5 40 320"},
            {'D', 6, "0 0 0 10 2 10; @2 5 4 5 90 -90; 2 0 0 0"},
            {'E', 5.5, "5.5 10 0 10 0 0 5.5 0; 0 5 4.5 5"},
            {'F', 5.5, "5.5 10 0 10 0 0; 0 5 4.5 5"},
            {'G', 6.4, "@3.2 5 3.2 5 40 360; 6.4 5 3.6 5"},
            {'H', 6, "0 0 0 10; 6 0 6 10; 0 5 6 5"},
            {'I', 0, "0 0 0 10"},
            {'J', 5, "5 10 5 3; @2.5 3 2.5 3 0 -180"},
            {'K', 6, "0 0 0 10; 6 10 0 4; 2.2 6.2 6 0"},
            {'L', 5.5, "0 10 0 0 5.5 0"},
            {'M', 8, "0 0 0 10 4 0 8 10 8 0"},
            {'N', 6, "0 0 0 10 6 0 6 10"},
            {'O', 7, "@3.5 5 3.5 5 0 360"},
            {'P', 6.25, "0 0 0 10 3.5 10; @3.5 7.25 2.75 2.75 90 -90; 3.5 4.5 0 4.5"},
            {'Q', 7, "@3.5 5 3.5 5 0 360; 4.2 2.5 7 -0.5"},
            {'R', 6.25, "0 0 0 10 3.5 10; @3.5 7.25 2.75 2.75 90 -90; 3.5 4.5 0 4.5; "
                        "3.5 4.5 6.25 0"},
            {'S', 6, "@3 7.5 2.8 2.5 30 270; @3 2.5 3 2.5 90 -150"},
            {'T', 6, "0 10 6 10; 3 10 3 0"},
            {'U', 6, "0 10 0 3; @3 3 3 3 180 360; 6 3 6 10"},
            {'V', 6, "0 10 3 0 6 10"},
            {'W', 8, "0 10 2 0 4 10 6 0 8 10"},
            {'X', 6, "0 10 6 0; 0 0 6 10"},
            {'Y', 6, "0 10 3 5 6 10; 3 5 3 0"},
            {'Z', 6, "0 10 6 10 0 0 6 0"},
            {'[', 2, "2 10.5 0 10.5 0 -0.5 2 -0.5"},
            {'\\', 4, "0 10.5 4 -0.5"},
            {']', 2, "0 10.5 2 10.5 2 -0.5 0 -0.5"},
            {'^', 5, "0 6 2.5 10 5 6"},
            {'_', 6, "0 -1.5 6 -1.5"},
            {'`', 1.5, "0 10 1.5 8.5"},
            {'a', 5, "@2.5 3.5 2.5 3.5 0 360; 5 7 5 0"},
            {'b', 5, "0 10 0 0; @2.5 3.5 2.5 3.5 0 360"},
            {'c', 5, "@2.6 3.5 2.6 3.5 40 320"},
            {'d', 5, "5 10 5 0; @2.5 3.5 2.5 3.5 0 360"},
            {'e', 5, "0.05 3.5 5 3.5; @2.5 3.5 2.5 3.5 0 320"},
            {'f', 4, "1.5 0 1.5 8; @3.25 8 1.75 2 180 60; 0 7 3.5 7"},
            {'g', 5, "@2.5 3.5 2.5 3.5 0 360; 5 7 5 -1; @2.5 -1 2.5 2 0 -160"},
            {'h', 5, "0 10 0 0; @2.5 4.5 2.5 2.5 180 0; 5 4.5 5 0"},
            {'i', 0, "0 0 0 7; 0 9.2 0 9.5"},
            {'j', 2, "2 7 2 -1.5; @0.5 -1.5 1.5 1.5 0 -160; 2 9.2 2 9.5"},
            {'k', 4.8, "0 10 0 0; 4.5 7 0 2.5; 1.6 4 4.8 0"},
            {'l', 0, "0 10 0 0"},
            {'m', 7.6, "0 7 0 0; @1.9 5 1.9 2 180 0; 3.8 5 3.8 0; @5.7 5 1.9 2 180 0; "
                       "7.6 5 7.6 0"},
            {'n', 5, "0 7 0 0; @2.5 4.5 2.5 2.5 180 0; 5 4.5 5 0"},
            {'o', 5.2, "@2.6 3.5 2.6 3.5 0 360"},
            {'p', 5, "0 7 0 -3; @2.5 3.5 2.5 3.5 0 360"},
            {'q', 5, "5 7 5 -3; @2.5 3.5 2.5 3.5 0 360"},
            {'r', 4, "0 7 0 0; @2.75 4.5 2.75 2.5 180 60"},
            {'s', 4.6, "@2.3 5.25 2.1 1.75 20 270; @2.3 1.75 2.3 1.75 90 -150"},
            {'t', 3.5, "1.5 9.5 1.5 1 2 0.2 3.5 0; 0 7 3.5 7"},
            {'u', 5, "0 7 0 2.5; @2.5 2.5 2.5 2.5 180 360; 5 7 5 0"},
            {'v', 5, "0 7 2.5 0 5 7"},
            {'w', 7, "0 7 1.75 0 3.5 7 5.25 0 7 7"},
            {'x', 5, "0 7 5 0; 0 0 5 7"},
            {'y', 5, "0 7 2.5 0.2; 5 7 1.6 -2.5 1 -3 0.3 -3"},
            {'z', 5, "0 7 5 7 0 0 5 0"},
            {'{', 2.5, "2.5 10.5 1.5 10 1.2 6 0 5 1.2 4 1.5 0 2.5 -0.5"},
            {'|', 0, "0 10.5 0 -1.5"},
            {'}', 2.5, "0 10.5 1 10 1.3 6 2.5 5 1.3 4 1 0 0 -0.5"},
            {'~', 5.6, "0 4.4 0.8 5.2 1.8 5.4 3 4.8 4 4.4 5 4.6 5.6 5.2"},
            {0x00B0, 3, "@1.5 8.5 1.5 1.5 0 360"},                     // °
            {0x00B1, 6, "0 6 6 6; 3 3.5 3 8.5; 0 1 6 1"},              // ±
            {0x00D7, 6, "0.5 2 5.5 7; 0.5 7 5.5 2"},                   // ×
            {0x00D8, 7, "@3.5 5 3.5 5 0 360; 0 -0.5 7 10.5"},          // Ø
            {0x2300, 7, "@3.5 5 3.5 3.5 0 360; 0 0.5 7 9.5"},          // ⌀
        };
        std::map<char32_t, StrokeGlyph> out;
        for (const Def& d : defs) {
            StrokeGlyph g;
            g.w = d.w;
            std::string spec(d.s);
            std::size_t start = 0;
            while (start <= spec.size()) {
                std::size_t end = spec.find(';', start);
                if (end == std::string::npos) end = spec.size();
                std::string part = spec.substr(start, end - start);
                start = end + 1;
                const bool arc = part.find('@') != std::string::npos;
                for (char& c : part)
                    if (c == '@') c = ' ';
                std::vector<double> v;
                const char* p = part.c_str();
                char* q = nullptr;
                for (double x = std::strtod(p, &q); q != p; x = std::strtod(p, &q)) {
                    v.push_back(x);
                    p = q;
                }
                std::vector<std::array<double, 2>> pl;
                if (arc && v.size() == 6) {
                    const double a0 = v[4] * M_PI / 180.0, a1 = v[5] * M_PI / 180.0;
                    const int n = std::max(2, (int)std::ceil(std::fabs(a1 - a0) / (M_PI / 18.0)));
                    for (int i = 0; i <= n; ++i) {
                        const double t = a0 + (a1 - a0) * i / n;
                        pl.push_back({v[0] + v[2] * std::cos(t), v[1] + v[3] * std::sin(t)});
                    }
                } else {
                    for (std::size_t i = 0; i + 1 < v.size(); i += 2) pl.push_back({v[i], v[i + 1]});
                }
                if (pl.size() >= 2) g.strokes.push_back(std::move(pl));
            }
            out[d.cp] = std::move(g);
        }
        return out;
    }();
    return font;
}

constexpr double kStrokeFontGap = 2.4;  // inter-glyph spacing, font units

// Black-ink coverage canvas in sheet mm: overlapping strokes union via max coverage, so
// joins never double-darken. Pixel (i,j) covers [i,i+1)x[j,j+1) in image space.
struct InkCanvas {
    int W = 0, H = 0;
    double s = 1.0;            // px per mm
    double ox = 0.0, oy = 0.0; // sheet-mm at the image bottom-left
    std::vector<float> cov;

    double px(double x) const { return (x - ox) * s; }
    double py(double y) const { return H - (y - oy) * s; }
    void put(int x, int y, double a) {
        if (x < 0 || y < 0 || x >= W || y >= H || a <= 0.0) return;
        float& c = cov[(std::size_t)y * W + x];
        if (a > c) c = (float)std::min(1.0, a);
    }
    // Anti-aliased round-capped segment in pixel space, radius r px.
    void seg_px(double x0, double y0, double x1, double y1, double r) {
        const double len = std::hypot(x1 - x0, y1 - y0);
        if (len > 48.0) {  // keep each bbox small for long diagonals
            const int n = (int)std::ceil(len / 48.0);
            for (int i = 0; i < n; ++i)
                seg_px(x0 + (x1 - x0) * i / n, y0 + (y1 - y0) * i / n,
                       x0 + (x1 - x0) * (i + 1) / n, y0 + (y1 - y0) * (i + 1) / n, r);
            return;
        }
        const int ix0 = std::max(0, (int)std::floor(std::min(x0, x1) - r - 1));
        const int ix1 = std::min(W - 1, (int)std::ceil(std::max(x0, x1) + r + 1));
        const int iy0 = std::max(0, (int)std::floor(std::min(y0, y1) - r - 1));
        const int iy1 = std::min(H - 1, (int)std::ceil(std::max(y0, y1) + r + 1));
        const double dx = x1 - x0, dy = y1 - y0, l2 = dx * dx + dy * dy;
        for (int y = iy0; y <= iy1; ++y)
            for (int x = ix0; x <= ix1; ++x) {
                const double cx = x + 0.5, cy = y + 0.5;
                double t = l2 > 0 ? ((cx - x0) * dx + (cy - y0) * dy) / l2 : 0.0;
                t = std::clamp(t, 0.0, 1.0);
                const double d = std::hypot(cx - (x0 + t * dx), cy - (y0 + t * dy));
                put(x, y, std::clamp(r + 0.5 - d, 0.0, 1.0));
            }
    }
    void seg(const InkPoint& a, const InkPoint& b, double r) {
        seg_px(px(a[0]), py(a[1]), px(b[0]), py(b[1]), r);
    }
    // Stroke a polyline (sheet mm), optionally dashed with an on/off pattern in mm.
    void stroke(const InkPolyline& pl, double width_px, const double* pat, int npat) {
        const double r = 0.5 * width_px;
        if (!pat) {
            for (std::size_t i = 1; i < pl.size(); ++i) seg(pl[i - 1], pl[i], r);
            return;
        }
        int k = 0;
        double left = pat[0];
        for (std::size_t i = 1; i < pl.size(); ++i) {
            const InkPoint a = pl[i - 1], b = pl[i];
            const double L = std::hypot(b[0] - a[0], b[1] - a[1]);
            double t = 0.0;
            while (t < L - 1e-12) {
                const double step = std::min(left, L - t);
                if (k % 2 == 0) {
                    const double u0 = t / L, u1 = (t + step) / L;
                    seg({a[0] + (b[0] - a[0]) * u0, a[1] + (b[1] - a[1]) * u0},
                        {a[0] + (b[0] - a[0]) * u1, a[1] + (b[1] - a[1]) * u1}, r);
                }
                t += step;
                left -= step;
                if (left <= 1e-12) {
                    k = (k + 1) % npat;
                    left = pat[k];
                }
            }
        }
    }
    void arc(const InkArc& a, double width_px) {
        if (a.radius <= 0.0) return;
        const double sweep = a.sweep();
        // ≤ 0.1 px chord error.
        const double rpx = a.radius * s;
        const double step = rpx > 0.2 ? 2.0 * std::acos(std::max(-1.0, 1.0 - 0.1 / rpx)) : sweep;
        const int n = std::clamp((int)std::ceil(sweep / std::max(step, 1e-3)), 8, 4096);
        InkPolyline pl;
        pl.reserve(n + 1);
        for (int i = 0; i <= n; ++i) {
            const double t = a.a0 + sweep * i / n;
            pl.push_back({a.center[0] + a.radius * std::cos(t), a.center[1] + a.radius * std::sin(t)});
        }
        stroke(pl, width_px, nullptr, 0);
    }
    // Anti-aliased filled triangle (sheet mm).
    void tri(const std::array<InkPoint, 3>& t) {
        double X[3], Y[3];
        for (int i = 0; i < 3; ++i) { X[i] = px(t[i][0]); Y[i] = py(t[i][1]); }
        const double area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
        if (std::fabs(area) < 1e-9) return;
        const double sign = area > 0 ? 1.0 : -1.0;
        const int ix0 = std::max(0, (int)std::floor(std::min({X[0], X[1], X[2]})) - 1);
        const int ix1 = std::min(W - 1, (int)std::ceil(std::max({X[0], X[1], X[2]})) + 1);
        const int iy0 = std::max(0, (int)std::floor(std::min({Y[0], Y[1], Y[2]})) - 1);
        const int iy1 = std::min(H - 1, (int)std::ceil(std::max({Y[0], Y[1], Y[2]})) + 1);
        for (int y = iy0; y <= iy1; ++y)
            for (int x = ix0; x <= ix1; ++x) {
                const double cx = x + 0.5, cy = y + 0.5;
                double sd = -1e9;  // signed distance, negative inside
                for (int e = 0; e < 3; ++e) {
                    const int f = (e + 1) % 3;
                    const double ex = X[f] - X[e], ey = Y[f] - Y[e];
                    const double el = std::hypot(ex, ey);
                    if (el < 1e-12) continue;
                    const double d = -sign * (ex * (cy - Y[e]) - ey * (cx - X[e])) / el;
                    sd = std::max(sd, d);
                }
                put(x, y, std::clamp(0.5 - sd, 0.0, 1.0));
            }
    }
    // Text in the single-stroke font, cap height t.h mm, aligned per the contract.
    void text(const InkText& t) {
        const auto& font = stroke_font();
        const std::string in = ink_expand_callouts(t.text);
        std::vector<const StrokeGlyph*> glyphs;
        for (std::size_t i = 0; i < in.size();) {
            const char32_t cp = ink_utf8_next(in, i);
            auto it = font.find(cp);
            if (it == font.end()) it = font.find(cp == '\t' ? U' ' : U'?');
            glyphs.push_back(&it->second);
        }
        if (glyphs.empty()) return;
        const double k = t.h / 10.0;  // mm per font unit
        double width = 0.0;
        for (const StrokeGlyph* g : glyphs) width += (g->w + kStrokeFontGap) * k;
        width -= kStrokeFontGap * k;
        double x = t.pos[0];
        if (t.align == InkAlign::center) x -= 0.5 * width;
        else if (t.align == InkAlign::right) x -= width;
        const double base = t.baseline();
        const double r = 0.5 * std::max(1.0, 0.1 * t.h * s);  // ISO 3098: d = h/10
        for (const StrokeGlyph* g : glyphs) {
            for (const auto& st : g->strokes)
                for (std::size_t i = 1; i < st.size(); ++i)
                    seg({x + st[i - 1][0] * k, base + st[i - 1][1] * k},
                        {x + st[i][0] * k, base + st[i][1] * k}, r);
            x += (g->w + kStrokeFontGap) * k;
        }
    }
};

}  // namespace

// Rasterize a 2D DRAWING document to a PNG so the AI can SEE and self-review the drawing
// it just made — the same feedback loop it has for 3D parts (Bug D-1). Renders the active
// sheet (or the first sheet with view geometry) exactly as the vector exports do: the
// whole fixed sheet at ~5 px/mm (long side capped at 2400 px), white paper, black ink,
// ISO 128 line classes (thick 0.5 / thin 0.25 mm, dashed hidden, chain centre lines),
// filled arrowheads, sheet["frame"] (border, zones, title block, projection symbol),
// view["draw"] decorations and every annotation, with stroke-font text honouring
// align/valign. Returns {ok, path, visible, hidden, annotations, title_block}.
json drawing_render_png(const std::string& doc_id, const std::string& out_path,
                        bool highlight_text) {
    try {
        // drawing_get works on the drawing-session registry (its own locking); it throws
        // unknown_doc if doc_id isn't an open drawing.
        json full = chudware::doc::drawing_get(doc_id);
        const json& sheets = full["sheets"];
        if (!sheets.is_array() || sheets.empty())
            return json{{"ok", false},
                        {"reason", "drawing has no view geometry to render — add views, then Rebuild"}};
        const std::string active = full.value("active_sheet_id", std::string());
        auto has_geometry = [](const InkSheet& ink) {
            return !ink.visible.thick.empty() || !ink.hidden.dashed.empty();
        };
        InkSheet ink;
        const json* rendered = nullptr;
        for (const json& sheet : sheets)
            if (sheet.is_object() && sheet.value("id", std::string()) == active) {
                ink = pool_drawing_sheet(sheet);
                if (has_geometry(ink)) rendered = &sheet;
                break;
            }
        for (std::size_t i = 0; !rendered && i < sheets.size(); ++i) {
            ink = pool_drawing_sheet(sheets[i]);
            if (has_geometry(ink)) rendered = &sheets[i];
        }
        if (!rendered)
            return json{{"ok", false},
                        {"reason", "drawing has no view geometry to render — add views, then Rebuild"}};

        double minx = 0.0, miny = 0.0, maxx = ink.page_w, maxy = ink.page_h;
        if (!ink.fixed_page) {
            const InkBounds b = ink_bounds(ink);
            minx = b.minx - 10.0; miny = b.miny - 10.0;
            maxx = b.maxx + 10.0; maxy = b.maxy + 10.0;
        }
        if (!(maxx > minx) || !(maxy > miny))
            return json{{"ok", false}, {"reason", "degenerate drawing bounds"}};

        InkCanvas cv;
        cv.s = std::min(5.0, 2400.0 / std::max(maxx - minx, maxy - miny));
        cv.ox = minx;
        cv.oy = miny;
        cv.W = std::max(1, (int)std::ceil((maxx - minx) * cv.s));
        cv.H = std::max(1, (int)std::ceil((maxy - miny) * cv.s));
        cv.cov.assign((std::size_t)cv.W * cv.H, 0.0f);
        const double thin = std::max(1.0, kInkThin * cv.s);
        const double thick = std::max(1.8, kInkThick * cv.s);
        ink.for_each_layer([&](const InkLayer& l) {
            for (const auto& pl : l.thin) cv.stroke(pl, thin, nullptr, 0);
            for (const auto& a : l.arcs) cv.arc(a, thin);
            for (const auto& pl : l.dashed) cv.stroke(pl, thin, kInkDash, 2);
            for (const auto& pl : l.chain) cv.stroke(pl, thin, kInkChain, 4);
            for (const auto& pl : l.thick) cv.stroke(pl, thick, nullptr, 0);
            for (const auto& pl : l.chain_thick) cv.stroke(pl, thick, kInkChain, 4);
            for (const auto& t : l.tris) cv.tri(t);
            for (const auto& t : l.texts) cv.text(t);
        });

        std::vector<unsigned char> img((std::size_t)cv.W * cv.H * 3);
        for (std::size_t i = 0; i < cv.cov.size(); ++i) {
            const auto v = (unsigned char)std::lround(255.0 * (1.0 - cv.cov[i]));
            img[i * 3] = img[i * 3 + 1] = img[i * 3 + 2] = v;
        }
        // Tint only the paper under the labels, preserving the original black ink.
        if (highlight_text && rendered->contains("text_clearance")) {
            for (const auto& issue : rendered->at("text_clearance").at("findings")) {
                const bool tight = issue.at("code") == "text_tight";
                for (const char* key : {"a", "b"}) {
                    if (!issue.contains(key)) continue;
                    const auto& box = issue.at(key).at("bbox_mm");
                    const double left = cv.px(box[0]) - 3, right = cv.px(box[2]) + 3;
                    const double top = cv.py(box[3]) - 3, bottom = cv.py(box[1]) + 3;
                    for (int y = (int)std::clamp(top, 0.0, (double)cv.H); y < bottom && y < cv.H; ++y)
                        for (int x = (int)std::clamp(left, 0.0, (double)cv.W); x < right && x < cv.W; ++x) {
                            const bool border = std::min({x - left, right - x, y - top, bottom - y}) < 1.5;
                            auto* rgb = &img[(y * cv.W + x) * 3];
                            rgb[1] = std::min<int>(rgb[1], tight ? (border ? 168 : 235) : (border ? 52 : 212));
                            rgb[2] = std::min<int>(rgb[2], tight ? (border ? 0 : 163) : (border ? 52 : 212));
                        }
                }
            }
        }
        std::string png = encode_png_rgb(cv.W, cv.H, img);
        if (png.empty()) return json{{"ok", false}, {"reason", "png encode failed"}};
        std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
        if (!f) return json{{"ok", false}, {"reason", "cannot open output path"}};
        f.write(png.data(), static_cast<std::streamsize>(png.size()));
        if (!f) return json{{"ok", false}, {"reason", "png write failed"}};
        return json{{"ok", true}, {"path", out_path},
                    {"visible", static_cast<int>(ink.visible.thick.size())},
                    {"hidden", static_cast<int>(ink.hidden.dashed.size())},
                    {"annotations", ink.annotation_count},
                    {"title_block", !ink.frame.texts.empty()}};
    } catch (const OpError& e) {
        // Bug D-3 — review after a detail/section view. drawing_get() re-projects EVERY view
        // on each render; if a derived view (e.g. a detail whose parent is a section with a
        // degenerate cut plane) throws an OpError during re-projection, the whole render
        // aborts. The old catch flattened EVERY OpError to "not a drawing document", which is
        // wrong and undiagnosable (unknown_doc is the only case that actually means that).
        // Surface the real code+message so review_drawing reports WHY (and the orchestrator
        // can route a genuine derived-view-creation bug to drawing_session.cpp). A true
        // missing/closed drawing still reads clearly via the unknown_doc code.
        if (e.code == "unknown_doc")
            return json{{"ok", false}, {"reason", "not a drawing document"},
                        {"code", e.code}};
        return json{{"ok", false},
                    {"reason", std::string("drawing render failed: ") + e.what()},
                    {"code", e.code}};
    } catch (...) {
        return json{{"ok", false}, {"reason", "drawing render exception"}};
    }
}

// C1 (WS-C) — resolve one side of eval_compare: compile `doc_id` fresh, then pick either the
// named body ("b1".."bN", the same naming doc_eval_interference's members use, 1-based AICM
// order) or, by default, the fuse of every surviving solid body (mirrors doc_eval_interference's
// part-doc member collection). Caller already holds the DocLock.
TopoDS_Shape eval_compare_pick_shape(const std::string& doc_id, const json& params,
                                     const char* body_key) {
    Session& s = require_session(doc_id);
    CompileResult r = compile_session(s);
    if (r.shapes.empty())
        throw OpError("invalid_op", "eval_compare: document '" + doc_id + "' has no bodies",
                      {{"doc_id", doc_id}});
    if (params.contains(body_key) && params[body_key].is_string()) {
        const std::string name = params[body_key].get<std::string>();
        if (name.size() > 1 && name.front() == 'b') {
            try {
                std::size_t consumed = 0;
                const long idx = std::stol(name.substr(1), &consumed);
                if (consumed == name.size() - 1 && idx >= 1 &&
                    static_cast<std::size_t>(idx) <= r.shapes.size())
                    return r.shapes[static_cast<std::size_t>(idx) - 1];
            } catch (const std::exception&) {
            }
        }
        throw OpError("invalid_op",
                      "eval_compare: unknown body '" + name + "' in document '" + doc_id + "'",
                      {{"doc_id", doc_id}, {"body", name}});
    }
    if (r.shapes.size() == 1) return r.shapes.front();
    return ::geom::fuse_many(
        r.shapes.front(), std::vector<TopoDS_Shape>(r.shapes.begin() + 1, r.shapes.end()));
}

// C1 (WS-C reverse-engineering) — general shape-vs-shape comparison; see session.h /
// recon.h::compare_shapes for the full contract. Both docs compile fresh so a compare always
// reflects the latest edit on either side (no ensure_compiled cache reuse).
json doc_eval_compare(const json& params) {
    DocLock lk;
    const std::string doc_a_id = params.value("doc_a", std::string());
    const std::string doc_b_id = params.value("doc_b", std::string());
    if (doc_a_id.empty() || doc_b_id.empty())
        throw OpError("invalid_op", "eval_compare requires doc_a and doc_b",
                      {{"reason", "missing doc id"}});
    TopoDS_Shape shape_a = eval_compare_pick_shape(doc_a_id, params, "body_a");
    TopoDS_Shape shape_b = eval_compare_pick_shape(doc_b_id, params, "body_b");
    return chudware::doc::compare_shapes(shape_a, shape_b);
}

// PLM graphical diff (git-diff-for-a-3D-model) — see session.h for the full param/return
// contract. Both sides are compiled FRESH from their RECIPE via eval_compare_pick_shape (the
// vault stores feature recipes, never solved state, so the only honest way to diff two revisions
// is to re-solve each one and boolean the results), then three OCCT booleans split the pair into
// the three semantic sets the image encodes:
//   added     = B - A  -> green  (present in the NEWER revision only)
//   removed   = A - B  -> red    (present in the OLDER revision only)
//   unchanged = A ^ B  -> grey   (ghosted at alpha 96 in "context" mode, omitted in
//                                 "changes_only" so an internal change is not buried in bulk)
// Every view and BOTH modes frame the camera on the A∪B fuse, so two renders of the same pair
// register pixel-for-pixel and can be overlaid or flipped between. Orientation tint is off
// (annotate=false) — it blends 55% of a direction hue in and would destroy the red/green
// semantics. Degrades to {ok:false, degraded:true, reason} (still writing a plain render of B
// when it can) instead of throwing on a boolean failure.
json doc_render_diff(const nlohmann::json& params) {
    try {
        DocLock lk;
        const std::string doc_a_id = params.value("doc_a", std::string());
        const std::string doc_b_id = params.value("doc_b", std::string());
        if (doc_a_id.empty() || doc_b_id.empty())
            throw OpError("invalid_op", "render_diff requires doc_a and doc_b",
                          {{"reason", "missing doc id"}});
        const std::string out_path = params.value("out_path", std::string());
        if (out_path.empty())
            throw OpError("invalid_op", "render_diff requires out_path",
                          {{"reason", "missing out_path"}});
        const std::string mode =
            params.value("mode", std::string("context")) == "changes_only" ? "changes_only"
                                                                          : "context";
        const bool label = params.value("annotate", true);
        int W = 640, H = 480;
        if (params.contains("width") && params["width"].is_number())
            W = (int)std::lround(params["width"].get<double>());
        if (params.contains("height") && params["height"].is_number())
            H = (int)std::lround(params["height"].get<double>());
        W = std::max(64, std::min(4096, W));
        H = std::max(64, std::min(4096, H));

        const TopoDS_Shape shape_a = eval_compare_pick_shape(doc_a_id, params, "body_a");
        const TopoDS_Shape shape_b = eval_compare_pick_shape(doc_b_id, params, "body_b");

        // recon.cpp keeps volume_or_zero file-local; the same fail-soft |Mass()| here.
        auto vol_of = [](const TopoDS_Shape& s) -> double {
            if (s.IsNull()) return 0.0;
            try {
                GProp_GProps p;
                BRepGProp::VolumeProperties(s, p);
                return std::abs(p.Mass());
            } catch (...) {
                return 0.0;
            }
        };
        // Disconnected-region count: TopExp_Explorer(TopAbs_SOLID) yields the shape itself when
        // it already IS a solid, so this is 1 for a single solid and N for a compound of N.
        auto n_solids = [](const TopoDS_Shape& s) -> int {
            if (s.IsNull()) return 0;
            int n = 0;
            for (TopExp_Explorer ex(s, TopAbs_SOLID); ex.More(); ex.Next()) ++n;
            return n;
        };

        const ResolvedView rv = resolve_view_spec(params.value("view", json()));
        const float kAdded[3]     = {0.16f, 0.72f, 0.32f};
        const float kRemoved[3]   = {0.86f, 0.24f, 0.24f};
        const float kUnchanged[3] = {0.62f, 0.64f, 0.67f};

        // Two bodies that nearly coincide can keep the kernel busy for minutes.
        constexpr double kBooleanSeconds = 60.0;
        bool too_slow = false;
        // Stable camera frame = A∪B. If the fuse fails, the concatenation of both sides' own
        // tessellations bounds the same union well enough to keep the framing shared.
        std::vector<aicm::AicmBody> frame;
        {
            TopoDS_Shape uni;
            try {
                TopTools_ListOfShape args, tools;
                args.Append(shape_a);
                tools.Append(shape_b);
                BRepAlgoAPI_Fuse fuse_op;
                fuse_op.SetArguments(args);
                fuse_op.SetTools(tools);
                fuse_op.SetFuzzyValue(1e-4);
                Handle(SelfIntersectBudget) limit = new SelfIntersectBudget(kBooleanSeconds);
                fuse_op.Build(limit->Start());
                too_slow = limit->broke();
                if (fuse_op.IsDone() && !too_slow) uni = fuse_op.Shape();
            } catch (const Standard_Failure&) {
            }
            if (!diff_body_from_shape(uni, 1, "frame", kUnchanged, frame)) {
                diff_body_from_shape(shape_a, 1, "frame_a", kUnchanged, frame);
                diff_body_from_shape(shape_b, 2, "frame_b", kUnchanged, frame);
            }
        }

        std::vector<aicm::AicmBody> draw;
        std::vector<unsigned char> alphas;
        auto push_body = [&](const TopoDS_Shape& s, uint32_t id, const char* nm,
                             const float col[3], unsigned char alpha) {
            if (diff_body_from_shape(s, id, nm, col, draw)) alphas.resize(draw.size(), alpha);
        };
        // One shared render+write tail so the degraded path produces a real image too. Same
        // encode_png_rgb + ofstream sequence doc_render_view uses.
        // `label` (params.annotate, default true) bakes the view name + legend + bbox dims
        // into the pixels. That is what an AI vision review needs from a bare PNG, but the
        // GUI already shows the view, the legend and the dimensions as real widgets, so it
        // asks for annotate:false and gets a clean image instead of a pixel-font overlay.
        auto write_png = [&]() -> bool {
            if (draw.empty() || frame.empty()) return false;
            std::string header;
            if (label) {
                const std::string dims = bbox_dims_label(frame);
                header = rv.name + "  DIFF  +added  -removed" +
                         (dims.empty() ? "" : "  " + dims);
            }
            std::vector<unsigned char> img;
            // min_painted=1: a changes_only render of one small added boss is legitimately
            // sparse and must not trip the default W*H/400 "nothing drawn" guard.
            if (!render_view_to_rgb(draw, {}, W, H, rv.dir, header, img, /*annotate=*/false,
                                    &alphas, &frame, /*min_painted=*/1))
                return false;
            const std::string png = encode_png_rgb(W, H, img);
            std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
            return (bool)f && (f.write(png.data(), (std::streamsize)png.size()), (bool)f);
        };

        // Booleans mirror recon.cpp::compare_shapes exactly (fuzzy 1e-4 + IsDone checks).
        // The split meets the same pairs of faces as the fuse: not worth a try after one that was
        // too slow.
        TopoDS_Shape common_s, removed_s, added_s;
        std::string bool_fail;
        try {
            ::geom::PairSplit split;
            if (!too_slow) {
                Handle(SelfIntersectBudget) limit = new SelfIntersectBudget(kBooleanSeconds);
                split = ::geom::split_pair(shape_a, shape_b, /*fuzzy=*/1e-4,
                                           /*want_b_minus_a=*/true, limit->Start());
                too_slow = limit->broke();
            }
            if (too_slow) bool_fail = "the kernel did not finish in 60 s";
            else if (split.common.IsNull()) bool_fail = "A^B common did not converge";
            else if (split.a_minus_b.IsNull()) bool_fail = "A-B cut did not converge";
            else if (split.b_minus_a.IsNull()) bool_fail = "B-A cut did not converge";
            else if (split_is_wrong(shape_a, shape_b, vol_of(split.common), vol_of(split.a_minus_b),
                                    vol_of(split.b_minus_a)))
                bool_fail = "the kernel lost part of the volume";
            else {
                common_s = std::move(split.common);
                removed_s = std::move(split.a_minus_b);
                added_s = std::move(split.b_minus_a);
            }
        } catch (const Standard_Failure& ex) {
            bool_fail = std::string("kernel exception: ") + ex.GetMessageString();
        }

        const double vol_a = vol_of(shape_a), vol_b = vol_of(shape_b);
        if (!bool_fail.empty()) {
            // No semantic split available — still hand the caller a plain grey render of B.
            draw.clear();
            alphas.clear();
            push_body(shape_b, 1, "b", kUnchanged, 255);
            const bool wrote = write_png();
            json out{{"ok", false},
                     {"degraded", true},
                     {"reason", "boolean_failed"},
                     {"error", bool_fail},
                     {"path", wrote ? out_path : std::string()},
                     {"view", rv.name},
                     {"mode", mode},
                     {"match_pct", nullptr},
                     {"added_volume_mm3", 0.0},
                     {"removed_volume_mm3", 0.0},
                     {"unchanged_volume_mm3", 0.0},
                     {"added_regions", 0},
                     {"removed_regions", 0},
                     {"identical", false}};
            // The volumes can be had without the pieces.
            if (const auto lines = split_by_lines(shape_a, shape_b)) {
                const double most = std::max(vol_a, vol_b);
                const double common = std::min(vol_a - lines->only_a, vol_b);
                int added = 0, removed = 0;
                for (const auto& region : lines->regions)
                    if (region.volume >= 1e-3) ++(region.only_a ? removed : added);
                out["method"] = "lines";
                out["match_pct"] = most > 1e-12 ? 100.0 * common / most : 100.0;
                out["added_volume_mm3"] = lines->only_b;
                out["removed_volume_mm3"] = lines->only_a;
                out["unchanged_volume_mm3"] = common;
                out["added_regions"] = added;
                out["removed_regions"] = removed;
            }
            return out;
        }

        const double common_vol = vol_of(common_s);
        const double removed_vol = vol_of(removed_s), added_vol = vol_of(added_s);
        const int added_regions = n_solids(added_s), removed_regions = n_solids(removed_s);
        const double denom = std::max(vol_a, vol_b);
        const double match_pct = denom > 1e-12 ? 100.0 * common_vol / denom : 100.0;
        const bool identical = added_regions == 0 && removed_regions == 0 &&
                               added_vol < 1e-6 && removed_vol < 1e-6;

        // Draw order per contract: added, removed, then the ghosted unchanged bulk.
        push_body(added_s, 1, "added", kAdded, 255);
        push_body(removed_s, 2, "removed", kRemoved, 255);
        if (mode == "context") push_body(common_s, 3, "unchanged", kUnchanged, 96);
        const bool wrote = write_png();

        json out{{"ok", wrote},
                 {"path", wrote ? out_path : std::string()},
                 {"view", rv.name},
                 {"mode", mode},
                 {"match_pct", match_pct},
                 {"added_volume_mm3", added_vol},
                 {"removed_volume_mm3", removed_vol},
                 {"unchanged_volume_mm3", common_vol},
                 {"added_regions", added_regions},
                 {"removed_regions", removed_regions},
                 {"identical", identical}};
        if (!wrote) {
            out["degraded"] = true;
            out["reason"] = draw.empty() ? "nothing to draw" : "render failed";
        }
        return out;
    } catch (const OpError& e) {
        return json{{"ok", false}, {"error", e.what()}, {"code", e.code}};
    } catch (...) {
        return json{{"ok", false}, {"reason", "render exception"}};
    }
}

}  // namespace chudware::doc
