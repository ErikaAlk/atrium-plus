#include "panel_glass_host.h"

#include "../clock.h"
#include "../log.h"
#include "../motion.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <utility>

namespace atrium {

namespace {

// A widget's ink follows a desktop that keeps changing (a slideshow's fade, about a second) once it has
// settled: cell by cell all along, the widgets were painted at every frame of it, and the render thread
// (the bar's too) was held up to 50 ms.
constexpr double kDesktopSettleMs = 250;

// Animate the material boundary in screen coordinates. Scaling the composed
// glass visual would also move already sampled desktop pixels with the panel.
bool AnimatePanelGlass(const GlassPanel& panel, double now, std::vector<GlassParams>& shapes)
{
    if (panel.popStartMs == 0)
        return false;
    const float elapsed = float(std::max(0.0, now - panel.popStartMs));
    if (panel.popOpen && elapsed >= 600)
        return false;
    float scale = 0.92f, velocity = 0;
    if (panel.popOpen)
        motion::kPop.Step(scale, velocity, 1.f, elapsed / 1000.f);
    else
        scale = 1.f - 0.05f * motion::EaseOut(elapsed / 130.f);
    const float opacity = panel.popOpen ? motion::EaseOut(elapsed / 160.f) : 1.f - motion::EaseOut(elapsed / 120.f);
    auto x = [&](float value) { return panel.popX + (value - panel.popX) * scale; };
    auto y = [&](float value) { return panel.popY + (value - panel.popY) * scale; };
    for (GlassParams& g : shapes) {
        g.shapeL = x(g.shapeL);
        g.shapeR = x(g.shapeR);
        g.shapeT = y(g.shapeT);
        g.shapeB = y(g.shapeB);
        g.radius *= scale;
        g.edge *= scale;
        g.inset *= scale;
        g.melt *= scale;
        g.tailX = x(g.tailX);
        g.tailHalfWidth *= scale;
        g.tailHeight *= scale;
        g.tailInset *= scale;
        g.rippleX = x(g.rippleX);
        g.rippleY = y(g.rippleY);
        g.rippleR *= scale;
        g.fade = 1.f - (1.f - g.fade) * opacity;
        for (int i = 0; i < int(g.partCount); ++i) {
            auto& bounds = g.parts[i];
            bounds[0] = x(bounds[0]);
            bounds[1] = y(bounds[1]);
            bounds[2] = x(bounds[2]);
            bounds[3] = y(bounds[3]);
            for (float& radius : g.partRadii[i])
                radius *= scale;
        }
    }
    return elapsed < (panel.popOpen ? 600.f : 130.f);
}

void UpdatePanelInkGrid(const Readback& rb, const Settings& settings, float panelScale, int w, int h, InkGrid& current, bool& dark, bool& inkOwed)
{
    const float padX = float(rb.origin.x), padY = float(rb.origin.y);
    const float cell = std::max(8.f, 20.f * panelScale);
    InkGrid grid;
    grid.w = std::max(1, int(std::ceil(float(w) / cell)));
    grid.h = std::max(1, int(std::ceil(float(h) / cell)));
    grid.cellX = float(w) / float(grid.w);
    grid.cellY = float(h) / float(grid.h);
    grid.dark.resize(size_t(grid.w) * size_t(grid.h));
    const std::wstring& tc = settings.textColor;
    const bool sameSize = current.w == grid.w && current.h == grid.h;
    int darkCells = 0;
    for (int y = 0; y < grid.h; ++y) {
        for (int x = 0; x < grid.w; ++x) {
            const size_t i = size_t(y) * size_t(grid.w) + size_t(x);
            const bool was = sameSize ? current.dark[i] != 0 : dark;
            bool d = was;
            if (tc == L"dark" || tc == L"light") {
                d = tc == L"dark";
            } else {
                const float x0 = float(x) * grid.cellX, y0 = float(y) * grid.cellY;
                const float lum = GlassLuma(settings, rb.RegionLuma(x0 + padX, y0 + padY, x0 + grid.cellX + padX, y0 + grid.cellY + padY));
                if (!was && lum > kDarkInkAbove)
                    d = true;
                else if (was && lum < kLightInkBelow)
                    d = false;
            }
            grid.dark[i] = d ? 1 : 0;
            darkCells += d ? 1 : 0;
        }
    }
    dark = 2 * darkCells >= int(grid.dark.size());
    if (!(grid == current)) {
        current = grid;
        inkOwed = true;
    }
}

} // namespace

GlassParams ParamsFor(const Settings& s, float scale, float insetDip)
{
    GlassParams p{};
    p.radius = float(s.cornerRadius * scale);
    p.edge = float(s.edge * scale);
    p.refract = float(s.refraction * scale);
    p.dispersion = float(s.dispersion);
    // The blur is a Gaussian of BlurSigmaDip(s.blur) DIP. Mip level L blurred by
    // the cubic B-spline has a variance of (5 * 4^L - 1) / 12 px^2; the shader
    // mixes in the sharp backdrop only below about half a pixel.
    const double sigma = BlurSigmaDip(s.blur) * scale;
    p.blurMix = float(std::min(1.0, sigma / 0.6));
    p.blurLod = float(std::max(0.0, 0.5 * std::log2((12 * sigma * sigma + 1) / 5)));
    const GlassTone tone = ToneFor(s, GlassDark());
    p.tintMix = tone.mix;
    p.tintR = tone.tint[0];
    p.tintG = tone.tint[1];
    p.tintB = tone.tint[2];
    p.tintA = 1;
    p.vibrancy = tone.vibrancy;
    p.shade = tone.shade;
    p.rimScreen = tone.rimScreen;
    p.highlight = float(s.highlight);
    p.shadow = float(s.shadow);
    p.dip = scale;
    p.inset = insetDip * scale;
    return p;
}

// Luminance of what the glass shows over a backdrop of luminance `backdrop`,
// the bar's rule for its ink.
float GlassLuma(const Settings& s, float backdrop)
{
    return ToneFor(s, GlassDark()).Luma(backdrop);
}

// The popups' glass: exactly the bar's material (D26), one set of parameters
// per piece of glass in the window.
void PanelParams(const Settings& s, float scale, const GlassPanel& p, std::vector<GlassParams>& out)
{
    out.clear();
    GlassParams g = ParamsFor(s, scale);
    g.inset = p.inset;
    if (p.shapes.empty()) {
        g.shapeL = g.shapeT = p.inset;
        g.shapeR = float(p.window.right - p.window.left) - p.inset;
        g.shapeB = float(p.window.bottom - p.window.top) - p.inset;
        g.radius = p.radius;
        out.push_back(g);
        return;
    }
    for (const GlassShape& sh : p.shapes) {
        g.shapeL = sh.left;
        g.shapeT = sh.top;
        g.shapeR = sh.right;
        g.shapeB = sh.bottom;
        g.radius = std::min(sh.radius, std::min(sh.right - sh.left, sh.bottom - sh.top) / 2);
        g.fade = sh.fade;
        g.rotate = sh.rotate;
        g.partCount = float(std::min<size_t>(sh.parts.size(), kMaxGlassParts));
        g.melt = sh.melt;
        g.partMix = sh.partMix;
        g.tailX = sh.tailX;
        g.tailHalfWidth = sh.tailHalfWidth;
        g.tailHeight = sh.tailHeight;
        g.tailInset = sh.tailInset;
        for (size_t i = 0; i < sh.parts.size() && i < kMaxGlassParts; ++i) {
            const GlassShape::Part& pt = sh.parts[i];
            g.parts[i][0] = pt.left;
            g.parts[i][1] = pt.top;
            g.parts[i][2] = pt.right;
            g.parts[i][3] = pt.bottom;
            for (int k = 0; k < 4; ++k)
                g.partRadii[i][k] = pt.radii[k];
        }
        out.push_back(g);
    }
}

PanelGlassHost::PanelGlassHost(Gpu gpu, HMONITOR captureMonitor, HANDLE wakeEvent, HANDLE frameEvent, bool remote, bool debugCapturable,
                               bool initialMayShowInCapture, CreateRendererFn createRenderer, ShowOwnWindowsFn showOwnWindows)
    : gpu_(std::move(gpu)),
      captureMonitor_(captureMonitor),
      frameEvent_(frameEvent),
      remote_(remote),
      debugCapturable_(debugCapturable),
      mayShowInCapture_(initialMayShowInCapture),
      createRenderer_(std::move(createRenderer)),
      showOwnWindows_(std::move(showOwnWindows)),
      desktop_(gpu_, wakeEvent)
{
}

bool PanelGlassHost::HasScreenPanelOnCaptureMonitor(const std::vector<GlassPanel>& panels) const
{
    return std::ranges::any_of(
        panels, [this](const GlassPanel& p) { return p.visible && !p.desktop && MonitorFromRect(&p.window, MONITOR_DEFAULTTONEAREST) == captureMonitor_; });
}

void PanelGlassHost::KeepFrame(ID3D11Texture2D* frame, bool hasScreenPanel)
{
    if (!frame)
        return;
    const double now = ClockMs();
    const double minInterval = BackupKeepIntervalMs(hasScreenPanel, now - panelMovedMs_);
    if (now - keptMs_ < minInterval)
        return;
    keptMs_ = now;
    D3D11_TEXTURE2D_DESC d{};
    frame->GetDesc(&d);
    D3D11_TEXTURE2D_DESC have{};
    if (lastFrame_)
        lastFrame_->GetDesc(&have);
    if (!lastFrame_ || have.Width != d.Width || have.Height != d.Height || have.Format != d.Format) {
        lastFrame_ = nullptr;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags = 0;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.CPUAccessFlags = 0;
        if (FAILED(gpu_.device->CreateTexture2D(&d, nullptr, lastFrame_.put())))
            return;
    }
    gpu_.context->CopyResource(lastFrame_.get(), frame);
    ++backupCopyCount_;
}

unsigned PanelGlassHost::TakeBackupCopyCount() { return std::exchange(backupCopyCount_, 0); }

bool PanelGlassHost::AnyOwed() const
{
    return std::ranges::any_of(panels_, [](const auto& e) { return e.second.owed; });
}

bool PanelGlassHost::AnyReadbackPending() const
{
    return std::ranges::any_of(panels_, [](const auto& e) { return e.second.renderer && e.second.renderer->ReadbackPending(); });
}

PanelGlassHost::StepResult PanelGlassHost::SyncPanelCaptures(const std::vector<GlassPanel>& panels, bool barKeepsOwnWindowsOut)
{
    // A menu or Stage Manager can remain on a different display from the Dock.
    std::erase_if(panelCaptures_, [&](const auto& entry) {
        return std::none_of(panels.begin(), panels.end(),
                            [&](const GlassPanel& p) { return !p.desktop && MonitorFromRect(&p.window, MONITOR_DEFAULTTONEAREST) == entry.first; });
    });
    for (const GlassPanel& p : panels) {
        HMONITOR monitor = MonitorFromRect(&p.window, MONITOR_DEFAULTTONEAREST);
        if (p.desktop || monitor == captureMonitor_ || panelCaptures_.contains(monitor))
            continue;
        PanelCapture& extra = panelCaptures_[monitor];
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(monitor, &info);
        extra.bounds = info.rcMonitor;
        HRESULT why = S_OK;
        bool elsewhere = false;
        if (remote_)
            extra.source = std::make_unique<WallpaperCapture>(gpu_, monitor, frameEvent_);
        else
            extra.source = DuplicationCapture::Create(gpu_, monitor, frameEvent_, why, elsewhere);
        if (!extra.source) {
            if (!showOwnWindows_(false))
                return StepResult::Exit;
            mayShowInCapture_ = false;
            extra.source = std::make_unique<MonitorCapture>(gpu_, monitor, frameEvent_);
        }
    }
    const bool canShow =
        barKeepsOwnWindowsOut && std::ranges::all_of(panelCaptures_, [](const auto& entry) { return entry.second.source->KeepsOwnWindowsOut(); });
    if (canShow != mayShowInCapture_) {
        if (!showOwnWindows_(canShow))
            return StepResult::Exit;
        mayShowInCapture_ = canShow;
    }
    return AcquirePanelCaptures();
}

PanelGlassHost::StepResult PanelGlassHost::AcquirePanelCaptures()
{
    for (auto& [monitor, extra] : panelCaptures_) {
        ID3D11Texture2D* frame = extra.source->Acquire();
        if (extra.source->Lost())
            return StepResult::Retry;
        extra.fresh = frame && !(debugCapturable_ && extra.texture);
        if (extra.fresh) {
            D3D11_TEXTURE2D_DESC desc{}, previous{};
            frame->GetDesc(&desc);
            if (extra.texture)
                extra.texture->GetDesc(&previous);
            if (!extra.texture || previous.Width != desc.Width || previous.Height != desc.Height || previous.Format != desc.Format) {
                extra.texture = nullptr;
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                desc.MiscFlags = desc.CPUAccessFlags = 0;
                desc.Usage = D3D11_USAGE_DEFAULT;
                winrt::check_hresult(gpu_.device->CreateTexture2D(&desc, nullptr, extra.texture.put()));
            }
            gpu_.context->CopyResource(extra.texture.get(), frame);
            // 交回副屏画面前提交复制命令，防止下一次捕获等待尚未提交的命令并占用设备。
            gpu_.context->Flush();
        }
        extra.source->Release();
    }
    return StepResult::Ok;
}

void PanelGlassHost::FinishBurst(PanelState& ps)
{
    if (ps.burstFrames >= 4) {
        wchar_t title[64] = {};
        InternalGetWindowText(ps.hwnd, title, 64);
        const double span = ps.burstLast - ps.burstStart;
        const wchar_t* action = ps.popPhase > 0 ? L"opening" : ps.popPhase < 0 ? L"closing" : L"animated";
        Log(L"render: %s glass %s %d presents in %.0f ms (%.0f fps), longest gap %.1f ms (moved %d, desktop %d, under %d, params %d)", title, action,
            ps.burstFrames, span, span > 0 ? 1000.0 * (ps.burstFrames - 1) / span : 0.0, ps.burstGap, ps.burstMoved, ps.burstDesktop, ps.burstReadback,
            ps.burstParams);
    }
    ps.burstFrames = 0;
    ps.burstMoved = ps.burstDesktop = ps.burstReadback = ps.burstParams = 0;
}

void PanelGlassHost::FlushIdleBursts(double now)
{
    for (auto& entry : panels_)
        if (entry.second.burstFrames && now - entry.second.burstLast > 250)
            FinishBurst(entry.second);
}

void PanelGlassHost::UpdatePanelBackdrop(PanelState& ps, const GlassPanel& p, ID3D11Texture2D* source, RECT monitorRect, double now, bool moved, bool changed,
                                         bool& newDesktop)
{
    GlassRenderer& r = *ps.renderer;
    if (p.desktop) {
        ID3D11Texture2D* pic = desktop_.Texture();
        // Again once the glass is on screen if its ink was never measured: the
        // first copy (before any present) is not compared, and a still desktop
        // would leave a widget with the default ink over any wallpaper.
        // A new picture of the desktop only counts where it changed under this glass (the
        // backdrop it copies: the window, the refraction margin, rounded out to 64 px).
        RECT around = p.window;
        InflateRect(&around, 128, 128);
        bool fresh = ps.desktopVersion != desktop_.Version();
        if (fresh && r.HasBackdrop() && ps.grid.w != 0 && !changed && !desktop_.ChangedSince(ps.desktopVersion, around)) {
            ps.desktopVersion = desktop_.Version();
            fresh = false;
        }
        // Consume the latest desktop frame on the same render loop as the bar.
        if (pic && (changed || fresh || !r.HasBackdrop() || ps.grid.w == 0)) {
            r.UpdateBackdrop(pic, p.window.left - desktop_.Origin().x, p.window.top - desktop_.Origin().y);
            newDesktop = fresh;
            ps.desktopVersion = desktop_.Version();
            if (fresh)
                ps.desktopMs = now;
        }
        return;
    }
    if (const auto extra = panelCaptures_.find(MonitorFromRect(&p.window, MONITOR_DEFAULTTONEAREST)); extra != panelCaptures_.end()) {
        const auto& picture = extra->second;
        if (picture.texture && (picture.fresh || moved || !r.HasBackdrop()))
            r.UpdateBackdrop(picture.texture.get(), p.window.left - picture.bounds.left, p.window.top - picture.bounds.top);
        return;
    }
    if (ID3D11Texture2D* below = source ? source : (moved || !r.HasBackdrop()) ? lastFrame_.get() : nullptr)
        r.UpdateBackdrop(below, p.window.left - monitorRect.left, p.window.top - monitorRect.top);
}

void PanelGlassHost::UpdatePanelInk(PanelState& ps, HWND hwnd, const Settings& settings, float panelScale, int w, int h, double now, bool& changed, bool& under)
{
    if (auto rb = ps.renderer->Poll()) {
        changed |= rb->changed;
        under = rb->changed;
        // The ink region by region (cells of about 20 DIP), from what
        // the glass shows there, each cell with the bar's hysteresis;
        // the popup's own ink is what most of it needs.
        UpdatePanelInkGrid(*rb, settings, panelScale, w, h, ps.grid, ps.dark, ps.inkOwed);
    }
    if (ps.inkOwed && ps.ink >= 0 && now - ps.desktopMs < kDesktopSettleMs) {
        inkDue_ = true;
    } else if (ps.inkOwed) {
        ps.inkOwed = false;
        PublishInk(hwnd, ps.grid);
        ps.ink = ps.dark ? 1 : 0;
        PostMessageW(hwnd, WM_GLASS_INK, WPARAM(ps.ink), 0);
    }
}

void PanelGlassHost::RecordPanelPresent(PanelState& ps, const GlassPanel& p, int w, int h, double now, double t0, double created, double t1, bool moved,
                                        bool newDesktop, bool under, bool same)
{
    ps.presentedGen = p.gen;
    GlassPresented(p.hwnd, p.gen);
    // A panel that holds the render thread up: what took the time (rate-limited).
    if (const double t2 = ClockMs(); t2 - t0 > 16 && t2 - slowLogged_ > 2000) {
        slowLogged_ = t2;
        wchar_t title[64] = {};
        InternalGetWindowText(p.hwnd, title, 64);
        Log(L"render: slow glass for %s: %.1f ms (renderer created in %.1f ms, backdrop %.1f ms, present %.1f ms)", title, t2 - t0, created, t1 - t0 - created,
            t2 - t1);
    }
    ps.burstMoved += moved ? 1 : 0;
    ps.burstDesktop += newDesktop ? 1 : 0;
    ps.burstReadback += under ? 1 : 0;
    ps.burstParams += same ? 0 : 1;
    ps.params = gp_;
    if (!ps.burstFrames || now - ps.burstLast > 250) {
        ps.burstStart = now;
        ps.burstGap = 0;
        ps.burstFrames = 0;
    } else {
        ps.burstGap = std::max(ps.burstGap, now - ps.burstLast);
    }
    ps.burstLast = now;
    ++ps.burstFrames;
    if (!ps.ready) {
        ps.ready = true;
        PostMessageW(p.hwnd, WM_GLASS_READY, 0, 0);
        wchar_t title[64] = {};
        InternalGetWindowText(p.hwnd, title, 64);
        Log(L"render: popup glass ready for %s (%dx%d px, %zu shapes, radius %.0f px, tint %.2f, ink %s)", title, w, h, gp_.size(),
            gp_.empty() ? 0.f : gp_[0].radius, gp_.empty() ? 0.f : gp_[0].tintMix, ps.dark ? L"dark" : L"light");
    }
}

PanelGlassHost::StepResult PanelGlassHost::RenderSinglePanel(const GlassPanel& p, const Settings& settings, RECT monitorRect, float barScale,
                                                             ID3D11Texture2D* source, uint64_t tick, double now, bool& moving)
{
    const int w = p.window.right - p.window.left, h = p.window.bottom - p.window.top;
    if (w <= 0 || h <= 0 || !IsWindow(p.hwnd))
        return StepResult::Ok;
    const float panelScale = float(GetDpiForWindow(p.hwnd)) / 96.f;
    PanelState& ps = panels_.try_emplace(p.hwnd, p.hwnd).first->second;
    const int bufferW = std::max(w, p.bufferW), bufferH = std::max(h, p.bufferH);
    const double t0 = ClockMs();
    double created = 0;
    if (!ps.renderer) {
        ps.renderer = createRenderer_(gpu_, p.hwnd, bufferW, bufferH, p.desktop);
        if (!ps.renderer)
            return StepResult::Ok;
        created = ClockMs() - t0;
    }
    GlassRenderer& r = *ps.renderer;
    const bool moved = !EqualRect(&ps.window, &p.window);
    bool changed = r.Width() != bufferW || r.Height() != bufferH || moved;
    if (ps.shown != p.shown) {
        // Shown again (a menu replaced by the next one between two frames): it waits for
        // its glass, which is drawn and announced anew; else a plain panel stands in.
        ps.shown = p.shown;
        ps.ready = false;
        changed = true;
    }
    bool newDesktop = false, under = false;
    ps.window = p.window;
    if (moved && !p.desktop && MonitorFromRect(&p.window, MONITOR_DEFAULTTONEAREST) == captureMonitor_)
        panelMovedMs_ = now;
    r.Resize(bufferW, bufferH);
    UpdatePanelBackdrop(ps, p, source, monitorRect, now, moved, changed, newDesktop);
    PanelParams(settings, panelScale, p, gp_);
    UpdatePanelInk(ps, p.hwnd, settings, panelScale, w, h, now, changed, under);
    if (p.rippleMs > 0 && now - p.rippleMs < 720) {
        const float u = float((now - p.rippleMs) / 720);
        for (GlassParams& g : gp_) {
            g.rippleX = p.rippleX;
            g.rippleY = p.rippleY;
            g.rippleR = 150 * barScale * (1 - (1 - u) * (1 - u) * (1 - u));
            g.rippleA = 0.8f * (1 - u) * (1 - u);
        }
        moving = true;
    }
    if (!r.HasBackdrop())
        return StepResult::Ok; // waits for the first capture frame under it
    const bool popping = AnimatePanelGlass(p, now, gp_);
    moving |= popping;
    const int phase = popping ? (p.popOpen ? 1 : -1) : 0;
    if (phase != ps.popPhase) {
        FinishBurst(ps);
        ps.popPhase = phase;
    }
    const double t1 = ClockMs();
    const bool same = gp_.size() == ps.params.size() && std::memcmp(gp_.data(), ps.params.data(), gp_.size() * sizeof(GlassParams)) == 0;
    if (p.animating && !popping && !changed && !ps.owed && same && r.HasPresented() && p.gen == ps.presentedGen)
        return StepResult::Ok;
    if (!changed && !ps.owed && r.HasPresented() && same) {
        ps.presentedGen = p.gen;
        GlassPresented(p.hwnd, p.gen);
        return StepResult::Ok;
    }
    // Once per composed frame (a new picture under it or new shapes may come in between),
    // and only when its last frame is on screen; else at the next tick.
    if ((ps.drawnTick == tick && !moved) || !r.Ready()) {
        ps.owed = true;
        return StepResult::Ok;
    }
    ps.owed = false;
    ps.drawnTick = tick;
    if (p.desktop)
        r.SetOffset(p.offset);
    if (!r.Present(gp_, nullptr))
        return StepResult::Retry;
    RecordPanelPresent(ps, p, w, h, now, t0, created, t1, moved, newDesktop, under, same);
    return StepResult::Ok;
}

PanelGlassHost::RenderResult PanelGlassHost::Render(const std::vector<GlassPanel>& panels, const Settings& settings, RECT monitorRect, float barScale,
                                                    ID3D11Texture2D* source, uint64_t tick, bool barKeepsOwnWindowsOut)
{
    inkDue_ = false;
    const double began = ClockMs();
    if (const StepResult cap = SyncPanelCaptures(panels, barKeepsOwnWindowsOut); cap != StepResult::Ok)
        return {cap, false};
    const double captured = ClockMs();
    for (auto it = panels_.begin(); it != panels_.end();) {
        const bool listed = std::ranges::any_of(panels, [&](const GlassPanel& p) { return p.hwnd == it->first; });
        if (!listed)
            FinishBurst(it->second);
        it = listed ? std::next(it) : panels_.erase(it);
    }
    const double now = ClockMs();
    // Widgets sample the desktop, never the windows above them; only a
    // new picture of it (or a move) draws their glass again.
    const bool widgets = std::ranges::any_of(panels, [](const GlassPanel& p) { return p.desktop && p.visible; });
    desktop_.Update(widgets ? settings.widgetBackdrop : std::wstring(L"off"));
    const double desktopDone = ClockMs();
    FlushIdleBursts(now);
    bool moving = false;
    double slowest = 0;
    HWND slowestPanel = nullptr;
    for (const GlassPanel& p : panels) {
        const double t = ClockMs();
        const StepResult res = RenderSinglePanel(p, settings, monitorRect, barScale, source, tick, now, moving);
        if (const double took = ClockMs() - t; took > slowest) {
            slowest = took;
            slowestPanel = p.hwnd;
        }
        if (res != StepResult::Ok)
            return {res, moving};
    }
    // 玻璃拖住渲染线程（Dock 同时停帧）时记下各阶段耗时，限频。
    if (const double total = ClockMs() - began; total > 24 && ClockMs() - heldLogged_ > 2000) {
        heldLogged_ = ClockMs();
        wchar_t title[64] = {};
        if (slowestPanel)
            InternalGetWindowText(slowestPanel, title, 64);
        Log(L"render: popups and widgets held the thread %.1f ms (other displays' captures %.1f, desktop backdrop %.1f, slowest panel %s %.1f)", total,
            captured - began, desktopDone - captured, title[0] ? title : L"-", slowest);
    }
    return {StepResult::Ok, moving};
}

} // namespace atrium
