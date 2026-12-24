// result_ramp.h — THE result colormap ramp (SolidWorks-style "jet": blue -> cyan -> green ->
// yellow -> red). Single source for Renderer::buildLut (the 256x1 LUT texture the result shader
// samples with the normalized scalar t in [0,1]) and the viewport legend bar (ui/legend.cpp), so
// the legend can never drift from the shaded body. A second ramp, for people who do not see red and
// green apart, takes its place when that setting is on. Header-only, GL-free.
#pragma once

namespace result_ramp {

// Per-activation display policy. Other result fields retain the default low=blue auto range.
struct Display {
    bool reversed = false;
    bool fixedRange = false;
    float min = 0.0f, max = 1.0f;
    // Above 0: every value below it is a failure and gets kFail, one flat colour with a hard edge.
    // The ramp then covers failBelow..max, low = orange, so no safe value looks like a failure.
    float failBelow = 0.0f;
    bool operator==(const Display& other) const {
        return reversed == other.reversed && fixedRange == other.fixedRange &&
               min == other.min && max == other.max && failBelow == other.failBelow;
    }
};

// Control stops (t, r, g, b) in sRGB 0..1, ascending t, first at 0 and last at 1.
struct Stop {
    float t, r, g, b;
};
inline constexpr Stop kStops[] = {
    {0.00f, 0.00f, 0.10f, 0.55f},  // deep blue
    {0.25f, 0.00f, 0.70f, 0.90f},  // cyan
    {0.50f, 0.10f, 0.80f, 0.20f},  // green
    {0.75f, 0.95f, 0.85f, 0.00f},  // yellow
    {1.00f, 0.85f, 0.10f, 0.10f},  // red
};
inline constexpr float kFail[3] = {0.40f, 0.00f, 0.08f};  // dark red, on no other stop
inline constexpr float kFailRampTop = 0.85f;               // ramp position just above failBelow
inline constexpr int kStopCount = (int)(sizeof(kStops) / sizeof(kStops[0]));

// "Viridis" (public domain, CC0): dark purple -> blue-green -> yellow, brighter all the way up, so
// the order of the colours is clear with any colour vision and in a grey print. kFail stays distinct
// from the part of it that is used above failBelow.
inline constexpr Stop kColorBlindStops[] = {
    {0.000f, 0.267f, 0.005f, 0.329f}, {0.125f, 0.278f, 0.174f, 0.448f},
    {0.250f, 0.230f, 0.322f, 0.546f}, {0.375f, 0.173f, 0.449f, 0.558f},
    {0.500f, 0.128f, 0.567f, 0.551f}, {0.625f, 0.158f, 0.684f, 0.502f},
    {0.750f, 0.369f, 0.789f, 0.383f}, {0.875f, 0.678f, 0.864f, 0.190f},
    {1.000f, 0.993f, 0.906f, 0.144f},
};
inline constexpr int kColorBlindStopCount = (int)(sizeof(kColorBlindStops) / sizeof(kColorBlindStops[0]));

// Which ramp every result uses: Settings::colorBlindResults, set by the viewport each frame. Whoever
// keeps colours made from the ramp makes them again when this changes.
inline bool colorBlind = false;

// Piecewise-linear sample of the ramp at t (clamped to [0,1]) into rgb[3] (sRGB 0..1).
inline void sample(float t, float rgb[3]) {
    if (!(t > 0.0f)) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    const Stop* stops = colorBlind ? kColorBlindStops : kStops;
    const int count = colorBlind ? kColorBlindStopCount : kStopCount;
    int k = 0;
    while (k < count - 2 && t > stops[k + 1].t) ++k;
    float span = stops[k + 1].t - stops[k].t;
    if (span < 1e-6f) span = 1e-6f;
    const float f = (t - stops[k].t) / span;
    rgb[0] = stops[k].r + (stops[k + 1].r - stops[k].r) * f;
    rgb[1] = stops[k].g + (stops[k + 1].g - stops[k].g) * f;
    rgb[2] = stops[k].b + (stops[k + 1].b - stops[k].b) * f;
}

// The colour of `value` on a scale from lo to hi: what the result shader draws and the legend shows.
inline void color(const Display& d, float value, float lo, float hi, float rgb[3]) {
    if (d.failBelow > 0.0f) {
        if (value < d.failBelow) {
            for (int c = 0; c < 3; ++c) rgb[c] = kFail[c];
            return;
        }
        const float s = (value - d.failBelow) / (hi - d.failBelow);
        sample(kFailRampTop * (1.0f - (s < 1.0f ? s : 1.0f)), rgb);
        return;
    }
    const float t = (value - lo) / (hi - lo);
    sample(d.reversed ? 1.0f - (t > 0.0f ? (t < 1.0f ? t : 1.0f) : 0.0f) : t, rgb);
}

}  // namespace result_ramp
