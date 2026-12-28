#pragma once
// The 3D signs of simulation boundary conditions, as flat line and triangle lists. Every kind has
// its own shape, so a sign is readable without its colour. No GL and no ImGui here:
// host/tests/test_bc_glyphs.cpp checks the directions and the sizes.
#include <array>
#include <cstdint>
#include <vector>

#include "face_samples.h"

namespace render {

enum class BcKind : uint8_t {
    Fixed, Roller, Spring,                         // held: everything / some directions / but gives way
    Force, Pressure, Moment, Shake,                // mechanical input
    Temperature, HeatFlux, HeatPower, Convection,  // thermal
    Contact, Bond, Bolt, Mass, Sensor,             // joints and carried parts, places that are watched
    Inlet, Outlet, Wall,                           // fluid ports
    Preserve, Exclude,                             // topology regions
};

// Conditions of one family share a colour role.
enum class BcFamily : uint8_t { Support, Load, Temperature, Heat, Convection, Joint, In, Out, Wall,
                                Preserve, Exclude, Count };
BcFamily bcFamily(BcKind kind);

struct BcGeometry {
    std::vector<float> segs;  // x0,y0,z0, x1,y1,z1 per line
    std::vector<float> tris;  // nine numbers per triangle
};

struct BcSign {
    BcKind kind = BcKind::Fixed;
    std::array<float, 3> vec{};     // force, moment axis, shaking or inlet direction (world)
    bool outward = false;           // pressure that pulls, heat that leaves
    bool alternating = false;       // fully reversed: also drawn the other way
    std::array<bool, 3> held{true, true, true};  // Roller, Spring: world directions that are held
};

// One sign at `at`. `size` is the reach of a compact sign, `length` that of an arrow.
void appendBcSign(BcGeometry& out, const BcSign& sign, const FaceSample& at, float size,
                  float length);

// The signs over a whole face: sizes follow the model (`reach`), the gap between neighbours and the
// free space in front of the face. `strength` in [0, 1] shortens the arrows of a weaker load.
void appendBcFace(BcGeometry& out, const BcSign& sign, const FaceSamples& face, float reach,
                  float strength = 1.0f);

// A turning arrow about `axis` (right-hand rule) round `centre`.
void appendMoment(BcGeometry& out, const std::array<float, 3>& centre,
                  const std::array<float, 3>& axis, float radius);
void appendSensor(BcGeometry& out, const std::array<float, 3>& centre, float size);
// A carried mass: a solid diamond with a ring, in the outline of its box when that is known.
void appendMass(BcGeometry& out, const std::array<float, 3>& centre, float size, const std::array<float, 3>& box = {});
// A bolt from under its head to its nut (or into its thread).
void appendBolt(BcGeometry& out, const std::array<float, 3>& head,
                const std::array<float, 3>& nut, float diameter, bool tapped);
// A broken line, e.g. from a point of application to the face that carries it.
void appendDashes(BcGeometry& out, const std::array<float, 3>& from,
                  const std::array<float, 3>& to, float dash);

}  // namespace render
