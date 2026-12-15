#pragma once

#include "../settings.h"

#include <atomic>
#include <cmath>
#include <cstdint>

namespace atrium {

// The colour of the glass, measured on the macOS 27 Dock. Light appearance: the
// backdrop saturated 1.65 times, then mixed towards the tint (1 - transparency).
// Dark appearance, the same material as macOS draws it there: saturated 1.7 times,
// 0.457 of that mix towards 0.75 of the tint, bright parts pressed down
// (out = u - 0.277 u^2), and the rim light screened over the glass.
struct GlassTone {
    float vibrancy = 1;
    float mix = 0;
    float tint[3]{};
    float shade = 0;
    float rimScreen = 0;

    float Channel(int c, float x) const
    {
        const float u = x * (1 - mix) + tint[c] * mix;
        return u - shade * u * u;
    }
    // A grey backdrop of luminance x as the glass shows it.
    float Luma(float x) const { return 0.2126f * Channel(0, x) + 0.7152f * Channel(1, x) + 0.0722f * Channel(2, x); }

    // The same curve as amplitude * x^exponent + offset (the gamma transfer of
    // Direct2D and Composition), exact at 0, 1/2 and 1.
    struct Transfer {
        float amplitude, exponent, offset;
    };
    Transfer GammaTransfer(int c) const
    {
        const float offset = Channel(c, 0), amplitude = Channel(c, 1) - offset, half = Channel(c, 0.5f) - offset;
        const float exponent = amplitude > 1e-4f && half > 1e-4f ? std::log2(amplitude / half) : 1.f;
        return {amplitude, exponent, offset};
    }
};

inline GlassTone ToneFor(const Settings& s, bool dark)
{
    GlassTone t;
    const float mix = float(1.0 - s.transparency);
    const float rgb[3] = {float((s.tint >> 16) & 0xFF) / 255.f, float((s.tint >> 8) & 0xFF) / 255.f, float(s.tint & 0xFF) / 255.f};
    t.vibrancy = dark ? 1.7f : 1.65f;
    t.mix = dark ? 0.457f * mix : mix;
    for (int c = 0; c < 3; ++c)
        t.tint[c] = dark ? 0.75f * rgb[c] : rgb[c];
    t.shade = dark ? 0.277f : 0.f;
    t.rimScreen = dark ? 1.f : 0.f;
    return t;
}

// Whether this process draws its glass for the dark appearance (each process
// sets it from the Windows setting it follows).
inline std::atomic<bool> g_glassDark{false};
inline void SetGlassDark(bool dark) { g_glassDark.store(dark, std::memory_order_relaxed); }
inline bool GlassDark() { return g_glassDark.load(std::memory_order_relaxed); }

} // namespace atrium
