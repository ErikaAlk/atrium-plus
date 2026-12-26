// 从玻璃材质设置计算深浅色模式的颜色和亮度。
#pragma once

#include "../settings.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace atrium {

// 玻璃所在的界面。macOS 27 在菜单、聚焦搜索、通知、控制中心和程序坞上使用不同的光学参数。
enum class GlassScene : uint8_t { Widget, Dock, Menu, Spotlight, Control, Notification };

// 小组件和通知直接浮在壁纸上，深浅色随背后的画面切换：亮背景用浅色玻璃，暗背景用深色玻璃。
inline bool FollowsBackdrop(GlassScene scene) { return scene == GlassScene::Widget || scene == GlassScene::Notification; }
inline constexpr float kLightGlassAbove = 0.48f, kDarkGlassBelow = 0.38f;
inline bool DarkGlassOver(float backdrop, bool wasDark) { return wasDark ? backdrop <= kLightGlassAbove : backdrop < kDarkGlassBelow; }

// 一类界面的光学参数，长度单位为 DIP。curve 为假时色调取自 GlassTone 的程序坞曲线，模糊取自设置。
struct GlassLook {
    bool curve = false;
    float base = 0, linear = 1, shade = 0; // 灰阶输出 base + linear·x − shade·x²
    float gain = 1, gainSlope = 0;         // 彩度增益随亮度递减
    float sigmaNear = 0, sigmaWide = 0, wideMix = 0;
    float refraction = 20, edge = 11;
    float rimAmp = 0.30f, rimWidth = 1, rimPower = 0, rimScale = 1, rimSide = 1, glow = 0.082f;
    float outlineSide = 0, outlineEnds = 0, outlineFar = 0; // 轮廓外的深色细线：左右两侧、上下两边、再向外一层
    float shadow = 0, shadowSigma = 0, shadowDy = 0;        // shadowSigma 为 0 时沿用按边距计算的阴影
};

inline GlassLook LookFor(GlassScene scene, bool dark)
{
    GlassLook k;
    if (dark) {
        k.rimPower = 1.5f;
        k.rimScale = 1.3f;
    }
    if (scene == GlassScene::Widget) {
        k.curve = true;
        k.sigmaNear = 2.2f;
        if (dark) {
            k.base = 0.05f, k.linear = 0.861f, k.shade = 0.2175f, k.gain = 1.46f, k.gainSlope = 0.74f;
            k.shadow = 0.22f;
        } else {
            k.base = 0.17f, k.linear = 0.83f, k.gain = 1.12f;
            k.outlineSide = k.outlineEnds = 0.10f;
            k.shadow = 0.14f;
        }
        k.shadowSigma = 5, k.shadowDy = 3;
        return k;
    }
    k.rimWidth = 1.2f;
    if (scene == GlassScene::Dock) {
        k.rimSide = 0;
        k.outlineSide = 0.55f;
        k.shadowSigma = 5;
        k.shadowDy = 2;
        return k;
    }
    k.curve = true;
    k.sigmaNear = 4;
    if (scene == GlassScene::Control) {
        k.base = 0.1255f, k.linear = 0.608f, k.gain = 1.08f;
        k.sigmaNear = 3.6f;
        k.rimPower = 0, k.rimScale = 1.17f, k.rimSide = 0;
        k.outlineSide = 0.5f;
        k.shadowSigma = 5, k.shadowDy = 2;
        return k;
    }
    // 常规玻璃：菜单、聚焦搜索和通知共用色调与双尺度模糊。深色曲线的峰值约 0.37，白色窗口上的次文字对比度仍有 4.5 : 1。
    k.sigmaWide = 18, k.wideMix = 0.72f;
    if (dark) {
        k.base = 0.1255f, k.linear = 0.680f, k.shade = 0.468f, k.gain = 1.08f, k.gainSlope = 0.44f;
        k.rimWidth = 1.45f;
    } else {
        k.base = 0.533f, k.linear = 0.589f, k.shade = 0.126f, k.gain = 1.05f, k.gainSlope = 0.50f;
    }
    k.rimAmp = 0.27f, k.rimPower = 0.6f, k.rimScale = 1, k.glow = 0.06f;
    if (scene == GlassScene::Spotlight) {
        k.rimSide = 0.35f;
        k.outlineSide = k.outlineEnds = dark ? 0.95f : 0.31f;
        k.outlineFar = dark ? 0.20f : 0.13f;
        k.shadow = dark ? 0.62f : 0.35f, k.shadowSigma = 18, k.shadowDy = 20;
        return k;
    }
    k.shadowSigma = 16;
    if (scene == GlassScene::Notification) {
        // 横幅很矮，大范围模糊会把背后的画面抹成一块纯色，因此降低比例并加强边缘折射和高光。
        k.sigmaNear = 4.5f, k.wideMix = 0.15f;
        k.refraction = 22, k.edge = 14;
        k.rimAmp = 0.36f, k.rimSide = 0.8f, k.glow = 0.09f;
        k.outlineSide = dark ? 0.38f : 0.14f;
        k.outlineEnds = dark ? 0.f : 0.12f;
        k.shadow = 0.22f, k.shadowDy = 10;
        if (!dark)
            k.base = 0.35f, k.linear = 0.60f, k.shade = 0, k.gain = 1.35f, k.gainSlope = 0;
        return k;
    }
    k.refraction = 6, k.edge = 10, k.rimSide = 0.07f;
    k.outlineEnds = dark ? 0.f : 0.17f;
    k.outlineSide = dark ? 0.56f : 0.51f;
    k.shadow = 0.215f, k.shadowDy = 12;
    return k;
}

// macOS 27 程序坞实测曲线。深色模式压低亮部，边缘高光按底色衰减。
struct GlassTone {
    float vibrancy = 1;
    float mix = 0;
    float tint[3]{};
    float shade = 0;
    // 按界面实测的曲线：先由亮度取灰阶，再按 mix 混入染色，按 clear 靠近原背景。
    bool curve = false;
    float base[3]{};
    float linear = 1, gain = 1, gainSlope = 0, clear = 0;

    float Channel(int c, float x) const
    {
        if (curve) {
            const float tone = std::clamp(base[c] + linear * x - shade * x * x, 0.f, 1.f);
            const float tinted = tone * (1 - mix) + tint[c] * mix;
            return tinted * (1 - clear) + x * clear;
        }
        const float u = x * (1 - mix) + tint[c] * mix;
        return u - shade * u * u;
    }
    float Luma(float x) const { return 0.2126f * Channel(0, x) + 0.7152f * Channel(1, x) + 0.0722f * Channel(2, x); }

    // Direct2D 和 Composition 的伽马变换在 0、0.5、1 三点匹配原曲线。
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

inline GlassTone ToneFor(const Material& s, bool dark, GlassScene scene = GlassScene::Dock)
{
    GlassTone t;
    const float mix = float(1.0 - s.transparency);
    const float rgb[3] = {float((s.tint >> 16) & 0xFF) / 255.f, float((s.tint >> 8) & 0xFF) / 255.f, float(s.tint & 0xFF) / 255.f};
    t.vibrancy = dark ? 1.7f : 1.65f;
    t.mix = dark ? 0.457f * mix : mix;
    for (int c = 0; c < 3; ++c)
        t.tint[c] = dark ? 0.75f * rgb[c] : rgb[c];
    t.shade = dark ? 0.277f : 0.f;
    const GlassLook look = LookFor(scene, dark);
    if (!look.curve)
        return t;
    // 实测值对应液态预设的透明度；滑块向下时加重染色，向上时露出更多原背景。
    const double measured = Material{}.transparency;
    const float extra = float(std::max(0.0, (measured - s.transparency) / measured));
    t.curve = true;
    t.vibrancy = 1;
    t.mix = dark ? 0.457f * extra : extra;
    t.clear = float(std::max(0.0, (s.transparency - measured) / (1 - measured)));
    t.linear = look.linear;
    t.shade = look.shade;
    t.gain = look.gain;
    t.gainSlope = look.gainSlope;
    const float tintLuma = 0.2126f * t.tint[0] + 0.7152f * t.tint[1] + 0.0722f * t.tint[2];
    for (int c = 0; c < 3; ++c)
        t.base[c] = look.base + (t.tint[c] - tintLuma) * mix;
    return t;
}

inline GlassTone ToneFor(const Settings& settings, bool dark) { return ToneFor(settings.MaterialFor(MaterialSurface::Global), dark); }

inline std::atomic<bool> g_glassDark{false};
inline void SetGlassDark(bool dark) { g_glassDark.store(dark, std::memory_order_relaxed); }
inline bool GlassDark() { return g_glassDark.load(std::memory_order_relaxed); }

} // namespace atrium
