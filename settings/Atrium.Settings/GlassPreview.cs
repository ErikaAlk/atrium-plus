using System.Numerics;
using System.Runtime.CompilerServices;
using System.Runtime.Intrinsics;

namespace Atrium.Settings;

// CPU port of the glass pixel shader, used by the live specimen in the settings window.
//
// Source of truth: native/core/render/shaders/glass.hlsl (PS) for the per-pixel maths and
// ParamsFor() in native/core/bar.cpp for the parameter mapping. When either changes, change
// this file too. Differences from the GPU path, all deliberate:
//   - fwidth(d) is taken from the analytic gradient (|n.x| + |n.y|) instead of quad derivatives;
//   - the blur mip level is offset by log2(scale) so a bar drawn at 62 % blurs 62 % as far
//     (on screen the lod is relative to device pixels, here to the scaled-down specimen);
//   - the "screen" is the specimen photo (Photo.cs) with a CPU-built mip chain.

// 预览背景与原生着色器使用相同的重叠滤波权重。
internal sealed class Backdrop
{
    public readonly int Width, Height;
    public readonly byte[][] Mips;    // BGRA8, as the native renderer's UNORM texture
    public readonly int[] MipW, MipH;
    public byte[] Base => Mips[0];

    private Backdrop(int w, int h, byte[][] mips, int[] mw, int[] mh)
    {
        Width = w; Height = h; Mips = mips; MipW = mw; MipH = mh;
    }

    // The photo for a pw x ph pixel viewport onto an art of artW x artH DIP whose top-left
    // visible point is (x0, y0) DIP, at ppd pixels per DIP.
    public static Backdrop Create(int pw, int ph, double artW, double artH, double x0, double y0, double ppd, Photo? photo = null)
    {
        byte[] l0 = new byte[pw * ph * 4];
        (photo ?? Photo.Default).Paint(l0, pw, ph, (float)artW, (float)artH, (float)x0, (float)y0, (float)ppd);
        return FromPixels(pw, ph, l0);
    }

    internal static Backdrop FromPixels(int pw, int ph, byte[] l0)
    {
        var mips = new List<byte[]> { l0 };
        var mw = new List<int> { pw };
        var mh = new List<int> { ph };
        while (mw[^1] > 1 || mh[^1] > 1)
        {
            byte[] src = mips[^1];
            int sw = mw[^1], sh = mh[^1];
            int w = Math.Max(1, (sw + 1) / 2), h = Math.Max(1, (sh + 1) / 2);
            byte[] dst = new byte[w * h * 4];
            void Row(int y)
            {
                int row0 = Math.Max(2 * y - 1, 0) * sw;
                int row1 = 2 * y * sw;
                int row2 = Math.Min(2 * y + 1, sh - 1) * sw;
                int row3 = Math.Min(2 * y + 2, sh - 1) * sw;
                for (int x = 0; x < w; x++)
                {
                    int x0 = Math.Max(2 * x - 1, 0), x1 = 2 * x;
                    int x2 = Math.Min(x1 + 1, sw - 1), x3 = Math.Min(x1 + 2, sw - 1);
                    int o = (y * w + x) * 4;
                    for (int channel = 0; channel < 3; channel++)
                    {
                        int Horizontal(int row) => src[(row + x0) * 4 + channel] + src[(row + x3) * 4 + channel]
                            + 3 * (src[(row + x1) * 4 + channel] + src[(row + x2) * 4 + channel]);
                        int sum = Horizontal(row0) + Horizontal(row3) + 3 * (Horizontal(row1) + Horizontal(row2));
                        dst[o + channel] = (byte)((sum + 32) / 64);
                    }
                    dst[o + 3] = 255;
                }
            }
            if (w * h > 4096) Parallel.For(0, h, Row);
            else for (int y = 0; y < h; y++) Row(y);
            mips.Add(dst); mw.Add(w); mh.Add(h);
        }

        return new Backdrop(pw, ph, [.. mips], [.. mw], [.. mh]);
    }
}

// 玻璃所在的界面及其光学参数，与 native/core/render/glass_tone.h 的 GlassScene、GlassLook 保持一致。
internal enum GlassScene { Widget, Dock, Menu, Spotlight, Control, Notification }

// 小组件和通知的深浅色随背后的画面切换，阈值与 glass_tone.h 的 FollowsBackdrop、DarkGlassOver 相同。
internal static class GlassBackdrop
{
    private const float LightGlassAbove = 0.48f, DarkGlassBelow = 0.38f;

    public static bool Dark(BarSettings s, GlassScene scene, Func<float> backdrop)
    {
        if (scene is not (GlassScene.Widget or GlassScene.Notification)) return GlassTone.SystemDark;
        if (s.TextColor == "dark") return false;
        if (s.TextColor == "light") return true;
        float luma = backdrop();
        return GlassTone.SystemDark ? luma <= LightGlassAbove : luma < DarkGlassBelow;
    }
}

internal readonly record struct GlassLook(
    bool Curve, float Base, float Linear, float Shade, float Gain, float GainSlope,
    float SigmaNear, float SigmaWide, float WideMix, float Refraction, float Edge,
    float RimAmp, float RimWidth, float RimPower, float RimScale, float RimSide, float Glow,
    float OutlineSide, float OutlineEnds, float OutlineFar, float Shadow, float ShadowSigma, float ShadowDy)
{
    public static GlassLook For(GlassScene scene, bool dark)
    {
        var look = new GlassLook(false, 0, 1, 0, 1, 0, 0, 0, 0, 20, 11,
            0.30f, 1, dark ? 1.5f : 0, dark ? 1.3f : 1, 1, 0.082f, 0, 0, 0, 0, 0, 0);
        if (scene == GlassScene.Widget)
        {
            look = look with { Curve = true, SigmaNear = 2.2f, ShadowSigma = 5, ShadowDy = 3 };
            return dark
                ? look with { Base = 0.05f, Linear = 0.861f, Shade = 0.2175f, Gain = 1.46f, GainSlope = 0.74f, Shadow = 0.22f }
                : look with { Base = 0.17f, Linear = 0.83f, Gain = 1.12f, OutlineSide = 0.10f, OutlineEnds = 0.10f, Shadow = 0.14f };
        }
        look = look with { RimWidth = 1.2f, RimSide = 0, ShadowSigma = 5, ShadowDy = 2 };
        if (scene == GlassScene.Dock) return look with { OutlineSide = 0.55f };
        if (scene == GlassScene.Control)
        {
            return look with
            {
                Curve = true,
                Base = 0.1255f,
                Linear = 0.608f,
                Gain = 1.08f,
                SigmaNear = 3.6f,
                RimPower = 0,
                RimScale = 1.17f,
                OutlineSide = 0.5f
            };
        }
        // 常规玻璃：菜单、聚焦搜索和通知共用色调与双尺度模糊。
        look = look with { Curve = true, SigmaNear = 4, SigmaWide = 18, WideMix = 0.72f, RimAmp = 0.27f, RimPower = 0.6f, RimScale = 1, Glow = 0.06f };
        look = dark
            ? look with { Base = 0.1255f, Linear = 0.960f, Shade = 0.607f, Gain = 1.08f, GainSlope = 0.44f, RimWidth = 1.45f }
            : look with { Base = 0.533f, Linear = 0.589f, Shade = 0.126f, Gain = 1.05f, GainSlope = 0.50f };
        if (scene == GlassScene.Spotlight)
        {
            return look with
            {
                RimSide = 0.35f,
                OutlineSide = dark ? 0.95f : 0.31f,
                OutlineEnds = dark ? 0.95f : 0.31f,
                OutlineFar = dark ? 0.20f : 0.13f,
                Shadow = dark ? 0.62f : 0.35f,
                ShadowSigma = 18,
                ShadowDy = 20
            };
        }
        look = look with { ShadowSigma = 16 };
        if (scene == GlassScene.Notification)
        {
            // 横幅很矮，大范围模糊会把背后的画面抹成一块纯色，因此降低比例并加强边缘折射和高光。
            look = look with
            {
                SigmaNear = 4.5f,
                WideMix = 0.15f,
                Refraction = 22,
                Edge = 14,
                RimAmp = 0.36f,
                RimSide = 0.8f,
                Glow = 0.09f,
                OutlineSide = dark ? 0.38f : 0.14f,
                OutlineEnds = dark ? 0 : 0.12f,
                Shadow = 0.22f,
                ShadowDy = 10
            };
            return dark ? look : look with { Base = 0.35f, Linear = 0.60f, Shade = 0, Gain = 1.35f, GainSlope = 0 };
        }
        return look with
        {
            Refraction = 6,
            Edge = 10,
            RimSide = 0.07f,
            OutlineEnds = dark ? 0 : 0.17f,
            OutlineSide = dark ? 0.56f : 0.51f,
            Shadow = 0.215f,
            ShadowDy = 12
        };
    }
}

// 桌面玻璃色调与 native/core/render/glass_tone.h 保持一致。
internal readonly record struct GlassTone(float Vibrancy, float Mix, Vector3 Tint, float Shade,
    bool Curve = false, Vector3 Base = default, float Linear = 1, float Gain = 1, float GainSlope = 0, float Clear = 0)
{
    private static readonly BarSettings Measured = new();
    public static bool SystemDark { get; set; } = ReadSystemDark();

    public static bool ReadSystemDark() =>
        Microsoft.Win32.Registry.GetValue(@"HKEY_CURRENT_USER\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize",
            "SystemUsesLightTheme", 1) is int light && light == 0;

    public static GlassTone For(BarSettings s, bool dark, GlassScene scene = GlassScene.Dock)
    {
        float mix = (float)(1.0 - s.Transparency);
        var tint = new Vector3(((s.Tint >> 16) & 0xFF) / 255f, ((s.Tint >> 8) & 0xFF) / 255f, (s.Tint & 0xFF) / 255f);
        var look = GlassLook.For(scene, dark);
        if (!look.Curve)
            return dark ? new GlassTone(1.7f, 0.457f * mix, 0.75f * tint, 0.277f) : new GlassTone(1.65f, mix, tint, 0);
        if (dark) tint *= 0.75f;
        double measured = Measured.Transparency;
        float extra = (float)Math.Max(0, (measured - s.Transparency) / measured);
        float tintLuma = Vector3.Dot(tint, new Vector3(0.2126f, 0.7152f, 0.0722f));
        return new GlassTone(1, dark ? 0.457f * extra : extra, tint, look.Shade, true, new Vector3(look.Base) + (tint - new Vector3(tintLuma)) * mix,
            look.Linear, look.Gain, look.GainSlope, (float)Math.Max(0, (s.Transparency - measured) / (1 - measured)));
    }

    public float Channel(int c, float x)
    {
        if (Curve)
        {
            float tinted = Math.Clamp(Base[c] + Linear * x - Shade * x * x, 0, 1) * (1 - Mix) + Tint[c] * Mix;
            return tinted + (x - tinted) * Clear;
        }

        float u = x * (1 - Mix) + Tint[c] * Mix;
        return u - Shade * u * u;
    }

    public (float Amplitude, float Exponent, float Offset) GammaTransfer(int c)
    {
        float offset = Channel(c, 0), amplitude = Channel(c, 1) - offset, half = Channel(c, 0.5f) - offset;
        return (amplitude, amplitude > 1e-4f && half > 1e-4f ? MathF.Log2(amplitude / half) : 1f, offset);
    }
}

// GlassParams of glass.hlsl, in pixels of the target bitmap.
internal readonly record struct GlassSpec(
    float Radius, float Edge, float Refract, float Dispersion, float BlurLod, float BlurMix,
    float TintMix, Vector3 Tint, float Highlight, float Shadow, float Inset, float Dip, float Vibrancy,
    float Shade, GlassTone Tone, GlassLook Look, float WideLod, float Rim = 1,
    float WaveX = 0, float WaveWidth = 0, float WaveHeight = 0, bool FlatFace = false)
{
    public const double InsetDip = 14; // kInsetDip in bar.cpp: room for the drop shadow
    // SetScene 的 insetDip：各界面阴影需要的边距。
    public static double InsetFor(GlassScene scene) => scene switch
    {
        GlassScene.Menu => 36,
        GlassScene.Spotlight => 56,
        GlassScene.Control => 12,
        GlassScene.Notification => 28,
        _ => InsetDip,
    };
    public int RiseInset => (int)MathF.Ceiling(WaveHeight); // extra room above the base shape

    // Mirror of ParamsFor() in panel_glass_host.cpp. `scale` = target pixels per real DIP of the bar.
    public static GlassSpec For(BarSettings s, double scale, GlassScene scene = GlassScene.Widget, bool? darkGlass = null)
    {
        bool dark = darkGlass ?? GlassTone.SystemDark;
        var tone = GlassTone.For(s, dark, scene);
        var look = GlassLook.For(scene, dark);
        double spread = BarSettings.BlurSigmaDip(s.Blur) / BarSettings.BlurSigmaDip(Measured.Blur);
        double sigma = (look.SigmaNear > 0 ? look.SigmaNear * spread : BarSettings.BlurSigmaDip(s.Blur)) * scale;
        double shadow = look.ShadowSigma > 0
            ? look.Shadow * Math.Min(1, s.Shadow / Measured.Shadow) + Math.Max(0, s.Shadow - Measured.Shadow)
            : s.Shadow;
        return new GlassSpec(
            Radius: (float)(s.CornerRadius * scale),
            Edge: (float)(look.Edge * s.Edge / Measured.Edge * scale),
            Refract: (float)(look.Refraction * s.Refraction / Measured.Refraction * scale),
            Dispersion: (float)s.Dispersion,
            BlurLod: LodFor(sigma),
            BlurMix: (float)Math.Min(1.0, sigma / 0.6),
            TintMix: tone.Mix,
            Tint: tone.Tint,
            Highlight: (float)s.Highlight,
            Shadow: (float)shadow,
            Inset: (float)Math.Round(InsetFor(scene) * scale),
            Dip: (float)scale,
            Vibrancy: tone.Vibrancy,
            Shade: tone.Shade,
            Tone: tone,
            Look: look with { ShadowSigma = (float)(look.ShadowSigma * scale), ShadowDy = (float)(look.ShadowDy * scale) },
            WideLod: LodFor(look.SigmaWide * spread * scale));
    }

    private static readonly BarSettings Measured = new();
    private static float LodFor(double sigma) => (float)Math.Max(0.0, 0.5 * Math.Log2((12 * sigma * sigma + 1) / 5));
}

// One preview tile in stage DIP; the optional last tile is the bar below the widgets.
// Angle: degrees, clockwise about its centre (a tilted capsule); the picture is turned, not rendered turned.
internal readonly record struct GlassTile(double X, double Y, double W, double H, double Radius, double Angle = 0, GlassScene Scene = GlassScene.Widget);
internal sealed record GlassOverlay(int Width, int Height, byte[] Pixels, float Luma);

internal static class GlassRenderer
{
    // Each moving card owns transparent glass and its shadow, without pixels from the card in front.
    // scale > 0: tiles of a scaled-down desktop (the widget map), the glass scaled with them as DrawTiles does.
    public static GlassOverlay[] CardOverlays(Backdrop bg, BarSettings material, double rs, IReadOnlyList<GlassTile> tiles, double scale = 0)
    {
        var result = new GlassOverlay[tiles.Count];
        for (int i = 0; i < tiles.Count; i++)
        {
            var t = tiles[i];
            bool dark = GlassBackdrop.Dark(material, t.Scene, () => TileLuma(bg, t, rs));
            var spec = scale > 0 ? GlassSpec.For(material, scale * rs, t.Scene, dark) with { Radius = (float)(t.Radius * rs) }
                                 : GlassSpec.For(material, rs, t.Scene, dark) with { Radius = (float)(t.Radius * rs), Rim = t.Scene == GlassScene.Notification ? 1 : 0.12f };
            int inset = (int)spec.Inset, w = (int)Math.Round(t.W * rs), h = (int)Math.Round(t.H * rs);
            int pw = w + 2 * inset, ph = h + 2 * inset;
            byte[] px = new byte[pw * ph * 4];
            DrawOverlay(bg, px, (int)Math.Round(t.X * rs) - inset, (int)Math.Round(t.Y * rs) - inset, pw, ph, spec);
            result[i] = new GlassOverlay(pw, ph, px, MeanLuma(px, pw, inset, inset, inset + w, inset + h));
        }
        return result;
    }

    // 预览块背后画面的平均亮度。
    private static float TileLuma(Backdrop bg, GlassTile t, double rs)
    {
        int x = (int)Math.Round(t.X * rs), y = (int)Math.Round(t.Y * rs);
        int w = (int)Math.Round(t.W * rs), h = (int)Math.Round(t.H * rs);
        int left = Math.Clamp(x, 0, bg.Width - 1), top = Math.Clamp(y, 0, bg.Height - 1);
        return MeanLuma(bg.Base, bg.Width, left, top, Math.Clamp(x + w, left + 1, bg.Width), Math.Clamp(y + h, top + 1, bg.Height));
    }

    public static float[] DrawTiles(Backdrop bg, byte[] pixels, BarSettings material, double scale, double rs,
                                    IReadOnlyList<GlassTile> tiles, GlassTile? bar)
    {
        Buffer.BlockCopy(bg.Base, 0, pixels, 0, pixels.Length);
        float[] lumas = new float[tiles.Count];
        for (int i = 0; i < tiles.Count + (bar.HasValue ? 1 : 0); i++)
        {
            var t = i < tiles.Count ? tiles[i] : bar!.Value;
            var spec = GlassSpec.For(material, scale * rs, t.Scene, GlassBackdrop.Dark(material, t.Scene, () => TileLuma(bg, t, rs)));
            int inset = (int)spec.Inset;
            // Keep the same DIP-to-pixel arithmetic as GlassSpec.For with this tile's radius.
            var shape = spec with { Radius = (float)(t.Radius / scale * (scale * rs)) };
            int x = (int)Math.Round(t.X * rs), y = (int)Math.Round(t.Y * rs);
            int w = (int)Math.Round(t.W * rs), h = (int)Math.Round(t.H * rs);
            Draw(bg, pixels, x - inset, y - inset, w + 2 * inset, h + 2 * inset, shape);
            if (i < tiles.Count)
            {
                lumas[i] = MeanLuma(pixels, bg.Width, Math.Clamp(x, 0, bg.Width - 1), Math.Clamp(y, 0, bg.Height - 1),
                                   Math.Clamp(x + w, 1, bg.Width), Math.Clamp(y + h, 1, bg.Height));
            }
        }
        return lumas;
    }

    // Draws the glass window (winW x winH px, top-left at winX,winY; shape inset by p.Inset)
    // over `dst`, which must already hold the backdrop (bg.Base). BGRA8, opaque.
    public static void Draw(Backdrop bg, byte[] dst, int winX, int winY, int winW, int winH, GlassSpec p)
    {
        int y0 = Math.Max(0, -winY), y1 = Math.Min(winH, bg.Height - winY);
        if (y1 <= y0 || winW <= 0) return;
        Parallel.For(y0, y1, ly => Row(bg, dst, bg.Width, winX, winY, false, winX, winY, winW, winH, p, ly));
    }

    // The same glass alone: `dst` is the window (winW x winH), cleared to transparent, and gets
    // premultiplied BGRA (the shadow is black at its strength) to lay over the backdrop.
    public static void DrawOverlay(Backdrop bg, byte[] dst, int winX, int winY, int winW, int winH, GlassSpec p)
    {
        int y0 = Math.Max(0, -winY), y1 = Math.Min(winH, bg.Height - winY);
        if (y1 <= y0 || winW <= 0) return;
        Parallel.For(y0, y1, ly => Row(bg, dst, winW, 0, 0, true, winX, winY, winW, winH, p, ly));
    }

    [MethodImpl(MethodImplOptions.AggressiveOptimization)]
    private static void Row(Backdrop bg, byte[] dst, int stride, int dstX, int dstY, bool overlay, int winX, int winY, int winW, int winH,
                            GlassSpec p, int ly)
    {
        float w = winW, h = winH, inset = p.Inset;
        float bx = w * 0.5f - inset, by = (h - p.RiseInset) * 0.5f - inset;
        float r = MathF.Min(p.Radius, MathF.Min(bx, by));
        var corner = CornerProfile.For(bx * 2, by * 2, r);
        float py = ly + 0.5f, cy = py - (h + p.RiseInset) * 0.5f;
        float shadowK = 1f / MathF.Max(inset * 0.35f, 1f);
        float edge = MathF.Max(p.Edge, 1f);
        float lod = Math.Clamp(p.BlurLod, 0, bg.Mips.Length - 1);
        float faceLight = p.FlatFace ? 0 : 1;
        int xs = Math.Max(0, -winX), xe = Math.Min(winW, bg.Width - winX);
        int rowBase = (dstY + ly) * stride + dstX;
        bool needSharp = p.BlurMix < 1f, needSoft = p.BlurMix > 0f;
        var look = p.Look;
        float hair = 0.5f * p.Dip, wideLod = Math.Clamp(p.WideLod, 0, bg.Mips.Length - 1);
        bool lined = MathF.Max(look.OutlineSide, look.OutlineEnds) > 0;
        float reach = lined ? MathF.Max(1.5f, 2 * hair + 1) : 1.5f;

        float WideShadow(float x, float yy, float distance)
        {
            float v = Math.Clamp(Sd(x, WaveY(x, yy - look.ShadowDy, by, p), bx, by, r) / look.ShadowSigma, -6, 6);
            float from = inset * 0.55f, to = MathF.Max(inset - 0.5f, 1), g = Sat((distance - from) / MathF.Max(to - from, 1e-3f));
            return p.Shadow / (1 + MathF.Exp(v * (1.5976f + 0.07056f * v * v))) * (1 - g * g * (3 - 2 * g));
        }

        Vector3 Soft(float x, float yy)
        {
            var near = Blurred(bg, x, yy, lod);
            return look.WideMix > 0 ? Vector3.Lerp(near, Blurred(bg, x, yy, wideLod), look.WideMix) : near;
        }

        for (int lx = xs; lx < xe; lx++)
        {
            float px = lx + 0.5f, cx = px - w * 0.5f;
            float y = WaveY(cx, cy, by, p);
            float d = Sd(cx, y, bx, by, r);
            float ds = Sd(cx, WaveY(cx, cy - inset * 0.25f, by, p), bx, by, r);
            float shadowA = d < 0 ? 0 : p.Look.ShadowSigma > 0 ? WideShadow(cx, cy, d) : p.Shadow * MathF.Exp(-MathF.Max(ds, 0) * shadowK);
            int di = (rowBase + lx) * 4;

            if (d > reach)
            {
                if (shadowA > 0.002f)
                {
                    if (overlay) { dst[di + 3] = To8(shadowA); continue; }
                    float k = 1 - shadowA;
                    dst[di] = (byte)(dst[di] * k + 0.5f);
                    dst[di + 1] = (byte)(dst[di + 1] * k + 0.5f);
                    dst[di + 2] = (byte)(dst[di + 2] * k + 0.5f);
                }
                continue;
            }

            const float Eps = 1f;
            float yr = WaveY(cx + Eps, cy, by, p), yl = WaveY(cx - Eps, cy, by, p);
            float yd = WaveY(cx, cy + Eps, by, p), yu = WaveY(cx, cy - Eps, by, p);
            float gx = Sd(cx + Eps, yr, bx, by, r) - Sd(cx - Eps, yl, bx, by, r);
            float gy = Sd(cx, yd, bx, by, r) - Sd(cx, yu, bx, by, r);
            float gl = MathF.Sqrt(gx * gx + gy * gy);
            float nx = 0, ny = 0;
            if (gl > 1e-5f) { nx = gx / gl; ny = gy / gl; }

            float aa = MathF.Max(MathF.Abs(nx) + MathF.Abs(ny), 1e-3f); // fwidth(d)
            float edgeDistance = corner.Edge(MathF.Abs(cx) - bx + corner.Reach, MathF.Abs(y) - by + corner.Reach);
            if (p.WaveHeight > 0 && d >= -2)
            {
                // The deformed outline needs the implicit field's screen-space gradient.
                float ex = corner.Edge(MathF.Abs(cx + Eps) - bx + corner.Reach, MathF.Abs(yr) - by + corner.Reach) -
                           corner.Edge(MathF.Abs(cx - Eps) - bx + corner.Reach, MathF.Abs(yl) - by + corner.Reach);
                float ey = corner.Edge(MathF.Abs(cx) - bx + corner.Reach, MathF.Abs(yd) - by + corner.Reach) -
                           corner.Edge(MathF.Abs(cx) - bx + corner.Reach, MathF.Abs(yu) - by + corner.Reach);
                aa = MathF.Max((MathF.Abs(ex) + MathF.Abs(ey)) / 2, 1e-3f);
            }
            float cov = p.WaveHeight > 0 && d < -2 ? 1 : Sat(0.5f - edgeDistance / aa);
            if (lined && d > -2)
            {
                float inner = Sat(0.5f + hair - d), both = Sat(0.5f + 2 * hair - d);
                float strength = look.OutlineSide + (look.OutlineEnds - look.OutlineSide) * ny * ny;
                shadowA = 1 - (1 - shadowA) * (1 - Sat(inner * strength + (both - inner) * look.OutlineFar));
            }
            if (cov <= 0)
            {
                if (overlay) { dst[di + 3] = To8(shadowA); continue; }
                float k = 1 - shadowA;
                dst[di] = (byte)(dst[di] * k + 0.5f);
                dst[di + 1] = (byte)(dst[di + 1] * k + 0.5f);
                dst[di + 2] = (byte)(dst[di + 2] * k + 0.5f);
                continue;
            }

            float depth = MathF.Max(-d, 0);
            float t = Sat(1 - depth / edge);
            float ox = -nx * p.Refract * t * t, oy = -ny * p.Refract * t * t;

            float ix = px + winX, iy = py + winY; // position in the backdrop
            Vector3 sharp = default, soft = default;
            if (needSharp)
            {
                if (ox == 0 && oy == 0)
                {
                    sharp = Tex(bg, ix, iy, 0);
                }
                else
                {
                    sharp.X = Tex(bg, ix + ox * (1 + p.Dispersion), iy + oy * (1 + p.Dispersion), 0).X;
                    sharp.Y = Tex(bg, ix + ox, iy + oy, 0).Y;
                    sharp.Z = Tex(bg, ix + ox * (1 - p.Dispersion), iy + oy * (1 - p.Dispersion), 0).Z;
                }
            }
            if (needSoft)
            {
                float qx = ix + ox, qy = iy + oy;
                soft = Soft(qx, qy);
                if (p.Dispersion != 0 && (ox != 0 || oy != 0))
                {
                    soft.X = Soft(qx + ox * p.Dispersion, qy + oy * p.Dispersion).X;
                    soft.Z = Soft(qx - ox * p.Dispersion, qy - oy * p.Dispersion).Z;
                }
            }
            var col = sharp + (soft - sharp) * p.BlurMix;

            // Colour: the measured curve of the interface, or saturation, tint and the bright parts pressed down.
            float luma = Vector3.Dot(col, new Vector3(0.2126f, 0.7152f, 0.0722f));
            if (p.Tone.Curve)
            {
                var tone = p.Tone.Base + new Vector3(p.Tone.Linear * luma - p.Shade * luma * luma);
                var toned = tone + (col - new Vector3(luma)) * MathF.Max(0, p.Tone.Gain - p.Tone.GainSlope * luma);
                toned = Vector3.Clamp(toned, Vector3.Zero, Vector3.One);
                col = Vector3.Lerp(Vector3.Lerp(toned, p.Tint, p.TintMix), col, p.Tone.Clear);
            }
            else
            {
                col = Vector3.Clamp(new Vector3(luma) + (col - new Vector3(luma)) * p.Vibrancy, Vector3.Zero, Vector3.One);
                col += (p.Tint - col) * p.TintMix;
                col -= p.Shade * col * col;
            }

            float rimLine = look.RimAmp * Sat(1 - depth / MathF.Max(look.RimWidth * p.Dip, 1e-3f));
            float t2 = t * t;
            float light = p.Highlight * (p.Rim * rimLine + look.Glow * t2 * t2 * faceLight);
            light *= (look.RimSide + (1 - look.RimSide) * ny * ny) * look.RimScale;
            if (look.RimPower > 0)
            {
                var room = Vector3.Clamp(Vector3.One - col, Vector3.Zero, Vector3.One);
                col += light * new Vector3(MathF.Pow(room.X, look.RimPower), MathF.Pow(room.Y, look.RimPower), MathF.Pow(room.Z, look.RimPower));
            }
            else
            {
                col += new Vector3(light);
            }

            col = Vector3.Clamp(col, Vector3.Zero, Vector3.One);
            float a = cov + (1 - cov) * shadowA;
            if (overlay)
            {
                dst[di] = To8(col.Z * cov);
                dst[di + 1] = To8(col.Y * cov);
                dst[di + 2] = To8(col.X * cov);
                dst[di + 3] = To8(a);
                continue;
            }
            float inv = 1 - a;
            dst[di] = To8(col.Z * cov + dst[di] / 255f * inv);
            dst[di + 1] = To8(col.Y * cov + dst[di + 1] / 255f * inv);
            dst[di + 2] = To8(col.X * cov + dst[di + 2] / 255f * inv);
        }
    }

    // Mean brightness (0..1) of a rectangle of a BGRA frame; picks light or dark text on "auto".
    public static float MeanLuma(byte[] bgra, int stride, int x0, int y0, int x1, int y1)
    {
        double sum = 0; int n = 0;
        for (int y = y0; y < y1; y += 2)
        {
            for (int x = x0; x < x1; x += 3)
            {
                int i = (y * stride + x) * 4;
                sum += 0.0722 * bgra[i] + 0.7152 * bgra[i + 1] + 0.2126 * bgra[i + 2];
                n++;
            }
        }

        return n == 0 ? 0.5f : (float)(sum / n / 255.0);
    }

    // Same C3 bump as glass.hlsl; x and y are relative to the base shape's centre.
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static float WaveY(float x, float y, float by, GlassSpec p)
    {
        if (p.WaveHeight <= 0) return y;
        float u = (x - p.WaveX) / MathF.Max(p.WaveWidth, 1);
        float w = Sat(1 - u * u), lift = p.WaveHeight * w * w * w * w;
        return y + (by - y) * lift / (MathF.Max(2 * by, 1) + lift);
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static float Sd(float x, float y, float bx, float by, float r)
    {
        var corner = CornerProfile.For(bx * 2, by * 2, r);
        r = corner.Reach;
        float qx = MathF.Abs(x) - bx + r, qy = MathF.Abs(y) - by + r;
        if (MathF.Min(qx, qy) <= 0) return MathF.Max(qx, qy) - r;
        if (r <= 0) return MathF.Sqrt(qx * qx + qy * qy);
        float n = MathF.Sqrt(qx * qx + qy * qy), vx = 0, vy = 0, fx = 0, fy = 0;
        for (int i = 0; i < 2; i++)
        {
            vx = qx / n; vy = qy / n;
            float a = corner.A;
            float xx = vx * vx, yy = vy * vy, dx = a + (1 - a) * xx, dy = a + (1 - a) * yy;
            fx = 2 * vx * xx * (2 * a + (1 - a) * xx) / (dx * dx);
            fy = 2 * vy * yy * (2 * a + (1 - a) * yy) / (dy * dy);
            n *= 1 + (xx * xx / dx + yy * yy / dy - 1) / (vx * fx + vy * fy);
        }
        return (n - r) * (vx * fx + vy * fy) / MathF.Sqrt(fx * fx + fy * fy);
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static float Sat(float v) => v < 0 ? 0 : v > 1 ? 1 : v;

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static byte To8(float v) => (byte)(Sat(v) * 255f + 0.5f);

    // Bg.SampleLevel(Linear, ...) with trilinear filtering and clamped addressing.
    [MethodImpl(MethodImplOptions.AggressiveOptimization)]
    private static (float Near, float Far, float Blend) CubicAxis(float pixel, float scale)
    {
        float origin = MathF.Floor(pixel), t = pixel - origin, u = 1 - t;
        float blend = (1 + 3 * t + 3 * t * t - 2 * t * t * t) / 6;
        return ((origin + 0.5f - u * u * u / (6 * (1 - blend))) * scale,
                (origin + 1.5f + t * t * t / (6 * blend)) * scale, blend);
    }

    private static Vector3 CubicBackdrop(Backdrop bg, float x, float y, int level)
    {
        float scale = 1 << level;
        var (x0, x1, tx) = CubicAxis(x / scale - 0.5f, scale);
        var (y0, y1, ty) = CubicAxis(y / scale - 0.5f, scale);
        return Vector3.Lerp(Vector3.Lerp(Bilerp(bg, level, x0, y0), Bilerp(bg, level, x1, y0), tx),
                            Vector3.Lerp(Bilerp(bg, level, x0, y1), Bilerp(bg, level, x1, y1), tx), ty);
    }

    private static Vector3 Blurred(Backdrop bg, float x, float y, float lod)
    {
        int level = (int)lod;
        var color = CubicBackdrop(bg, x, y, level);
        return lod == level ? color : Vector3.Lerp(color, CubicBackdrop(bg, x, y, level + 1), lod - level);
    }

    private static Vector3 Tex(Backdrop bg, float x, float y, float lod)
    {
        int maxL = bg.Mips.Length - 1;
        if (lod < 0) lod = 0;
        if (lod >= maxL) return Bilerp(bg, maxL, x, y);
        int l0 = (int)lod;
        float f = lod - l0;
        var a = Bilerp(bg, l0, x, y);
        if (f < 1e-3f) return a;
        return a + (Bilerp(bg, l0 + 1, x, y) - a) * f;
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static Vector3 Bilerp(Backdrop bg, int level, float x, float y)
    {
        byte[] m = bg.Mips[level];
        int w = bg.MipW[level], h = bg.MipH[level];
        float s = 1f / (1 << level);
        x = x * s - 0.5f; y = y * s - 0.5f;
        float fx = MathF.Floor(x), fy = MathF.Floor(y);
        float tx = x - fx, ty = y - fy;
        int x0 = (int)fx, y0 = (int)fy;
        int x1 = Math.Clamp(x0 + 1, 0, w - 1), y1 = Math.Clamp(y0 + 1, 0, h - 1);
        x0 = Math.Clamp(x0, 0, w - 1); y0 = Math.Clamp(y0, 0, h - 1);
        int i00 = (y0 * w + x0) * 4, i10 = (y0 * w + x1) * 4, i01 = (y1 * w + x0) * 4, i11 = (y1 * w + x1) * 4;
        var a = Pixel(m, i00);
        var b = Pixel(m, i10);
        var c = Pixel(m, i01);
        var d = Pixel(m, i11);
        a += (b - a) * tx;
        c += (d - c) * tx;
        var color = (a + (c - a) * ty) * (1f / 255f);
        return new Vector3(color.Z, color.Y, color.X);
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static Vector4 Pixel(byte[] pixels, int offset)
    {
        uint bgra = Unsafe.ReadUnaligned<uint>(ref pixels[offset]);
        return Vector128.ConvertToSingle(Vector128.WidenLower(Vector128.WidenLower(Vector128.CreateScalarUnsafe(bgra).AsByte()))).AsVector4();
    }
}

// Runs the newest posted job on the thread pool, one at a time; jobs posted meanwhile replace
// each other, so a dragged slider never queues stale frames.
internal sealed class LatestWorker<T> where T : class
{
    private readonly Action<T> _run;
    private readonly Action<T, Exception>? _onError;
    private readonly Lock _lock = new();
    private T? _next;
    private bool _busy;
    private bool _stopped;

    public LatestWorker(Action<T> run, Action<T, Exception>? onError = null)
    {
        _run = run;
        _onError = onError;
    }

    public void Post(T job)
    {
        lock (_lock)
        {
            if (_stopped) return;
            _next = job;
            if (_busy) return;
            _busy = true;
        }
        Task.Run(Loop);
    }

    public void Stop()
    {
        lock (_lock) { _stopped = true; _next = null; }
    }

    private void Loop()
    {
        while (true)
        {
            T job;
            lock (_lock)
            {
                if (_next == null) { _busy = false; return; }
                job = _next;
                _next = null;
            }
            try { _run(job); }
            catch (Exception e)
            {
                System.Diagnostics.Debug.WriteLine("preview render failed: " + e);
                try { _onError?.Invoke(job, e); }
                catch (Exception cbEx) { System.Diagnostics.Debug.WriteLine("preview error handler failed: " + cbEx); }
            }
        }
    }
}

// Two BGRA buffers: the worker renders into one and swaps, the UI thread copies from the other.
internal sealed class FrameBuffers
{
    private readonly Lock _lock = new();
    private byte[] _front;
    public int Width { get; }
    public int Height { get; }
    // What came with the front buffer: its mean luminance, where it goes (DIP; an overlay's
    // top-left in its frame) and its pixels per DIP.
    public readonly record struct Placement(float Luma, double X, double Y, double Scale);
    private Placement _placed = new(0.5f, 0, 0, 1);

    public FrameBuffers(int w, int h)
    {
        Width = w; Height = h;
        _front = new byte[w * h * 4];
        Back = new byte[w * h * 4];
    }

    public byte[] Back { get; private set; }

    public void Publish(float luma, double x = 0, double y = 0, double scale = 1)
    {
        lock (_lock) { (_front, Back) = (Back, _front); _placed = new Placement(luma, x, y, scale); }
    }

    // The front buffer's pixels and its placement, read together (the next frame may be published meanwhile).
    public Placement WriteFront(Stream target)
    {
        lock (_lock)
        {
            target.Write(_front, 0, _front.Length);
            return _placed;
        }
    }
}
