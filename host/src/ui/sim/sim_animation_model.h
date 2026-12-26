// What a frame of an animated result shows. No GL and no ImGui: tests/test_sim_animation.cpp
// checks these numbers against the solved field.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

namespace ui::simanim {

enum class Kind {
    None,
    Load,    // static result: from no load to full load
    Shape,   // buckling: from the straight part to the buckled shape
    Swing,   // vibration: one full cycle of a mode, or of a shaken part
    Time,    // transient heat: the solved states, each at its time
    Motion,  // motion study: the solved positions
};

struct Clip {
    Kind kind = Kind::None;
    bool back = true;           // Load and Shape: return to the start
    bool sized = false;         // Swing: the movement was solved in millimetres
    bool circles = false;       // Swing: the part turns, so its points run in ellipses
    std::vector<double> times;  // Time: seconds of each solved state, ascending
    int states = 0;             // Time and Motion: how many solved states there are
    // The last frame leads into the first one, so a loop does not jump or stop.
    bool closed() const {
        return kind == Kind::Swing || kind == Kind::Motion ||
               ((kind == Kind::Load || kind == Kind::Shape) && back);
    }
};

struct Pose {
    float shape = 1.0f;  // times the solved displacement
    float late = 0.0f;   // times the displacement a quarter of a swing later
    float load = 1.0f;   // times the solved field
    int state = -1;      // solved state to show, or -1
    double time = 0.0;   // Time: seconds of simulated time
};

// `phase` runs from 0 to 1 over the clip.
inline Pose poseAt(const Clip& clip, double phase) {
    constexpr double kPi = 3.14159265358979323846;
    phase = std::clamp(phase, 0.0, 1.0);
    Pose pose;
    switch (clip.kind) {
    case Kind::Load:
    case Kind::Shape:
        // Slow at both ends, so the start and the full result can be read.
        pose.shape = pose.load = float(0.5 - 0.5 * std::cos((clip.back ? 2.0 : 1.0) * kPi * phase));
        break;
    case Kind::Swing:
        pose.shape = float(std::sin(2.0 * kPi * phase));
        pose.load = std::fabs(pose.shape);
        if (clip.circles) {  // the colour is the longest reach of each point, which it keeps
            pose.late = float(-std::cos(2.0 * kPi * phase));
            pose.load = 1.0f;
        }
        break;
    case Kind::Time: {
        if (clip.times.empty()) break;
        pose.time = clip.times.front() + phase * (clip.times.back() - clip.times.front());
        // The last solved state that has been reached; nothing between two states is made up.
        const double reached = pose.time + 1e-9 * (clip.times.back() - clip.times.front());
        pose.state = int(std::upper_bound(clip.times.begin(), clip.times.end(), reached) -
                         clip.times.begin()) - 1;
        break;
    }
    case Kind::Motion:
        if (clip.states > 0) pose.state = std::min(int(phase * clip.states + 1e-9), clip.states - 1);
        break;
    case Kind::None:
        break;
    }
    return pose;
}

// The phase at which the result is drawn exactly as solved.
inline double solvedPhase(const Clip& clip) {
    if (clip.kind == Kind::Swing) return 0.25;
    return (clip.kind == Kind::Load || clip.kind == Kind::Shape) && clip.back ? 0.5 : 1.0;
}

inline int frameCount(double seconds, double fps) {
    return std::max(1, int(std::lround(seconds * fps)));
}

inline double framePhase(const Clip& clip, int frame, int frames) {
    if (frames <= 1) return solvedPhase(clip);
    return clip.closed() ? double(frame) / frames : double(frame) / (frames - 1);
}

// What the scalars are multiplied by at part `load` of the load. A safety factor is a strength
// over a stress, so it grows as the stress falls.
inline float valueGain(bool safetyFactor, float load) {
    return safetyFactor ? 1.0f / std::max(load, 1e-6f) : load;
}

// "temperature@2.5" is the field at 2.5 s (contracts/mesh_format.md section 7). -1 for other names.
inline double stateTime(const std::string& field) {
    const std::size_t at = field.rfind('@');
    if (at == std::string::npos) return -1.0;
    try { return std::stod(field.substr(at + 1)); } catch (...) { return -1.0; }
}

}  // namespace ui::simanim
