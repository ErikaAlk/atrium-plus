// Renders the glass layers of popups and desktop widgets on the bar's render thread.
#pragma once

#include "../settings.h"
#include "capture.h"
#include "desktop_backdrop.h"
#include "glass_panel.h"
#include "glass_renderer.h"
#include "glass_tone.h"
#include "gpu.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace atrium {

// Ink over the glass (mean sRGB luminance of what it shows, 0..1): black and
// white text read equally well near 0.46, so dark ink from 0.50 up and light
// ink again below 0.42. Light grey windows (0.5..0.65) used to keep white text.
inline constexpr float kDarkInkAbove = 0.50f;
inline constexpr float kLightInkBelow = 0.42f;
// macOS 的深色菜单与聚焦搜索在任何背景上都用浅色字，曲线峰值约 0.51；调高透明度使玻璃更亮时才换深色字。
inline constexpr float kRegularDarkInkAbove = 0.56f;
inline constexpr float kRegularLightInkBelow = 0.52f;

inline constexpr double kBackupIdleIntervalMs = 250.0;
inline constexpr double kBackupActiveIntervalMs = 100.0;
inline constexpr double kBackupMovedWindowMs = 1000.0;

inline double BackupKeepIntervalMs(bool hasScreenPanel, double sinceMovedMs)
{
    return sinceMovedMs <= kBackupMovedWindowMs ? 0.0 : (hasScreenPanel ? kBackupActiveIntervalMs : kBackupIdleIntervalMs);
}

inline constexpr double kInkSettleMs = 250.0;

inline bool ShouldDeferPanelInk(bool inkOwed, int postedInk, double nowMs, double lastChangeMs, double settleMs = kInkSettleMs)
{
    return inkOwed && postedInk >= 0 && (nowMs - lastChangeMs) < settleMs;
}

inline bool ShouldWaitDesktopFrameHandle(bool anyScreenPaused, bool hasActiveDesktopPanel) { return !anyScreenPaused || hasActiveDesktopPanel; }

inline DWORD ComputeIdleWaitTimeoutMs(bool anyScreenPaused, bool desktopBackdropPending)
{
    if (!anyScreenPaused)
        return 1000;
    return desktopBackdropPending ? 1000 : INFINITE;
}

GlassParams ParamsFor(const Settings& s, float scale, float insetDip = 14.f, MaterialSurface surface = MaterialSurface::Global,
                      GlassScene scene = GlassScene::Dock, bool dark = GlassDark());
float GlassLuma(const Settings& s, float backdrop, MaterialSurface surface = MaterialSurface::Global, GlassScene scene = GlassScene::Dock,
                bool dark = GlassDark());
// light：浅色玻璃所占比例，0 为深色、1 为浅色，切换途中取中间值。
void PanelParams(const Settings& s, float scale, const GlassPanel& p, float light, std::vector<GlassParams>& out);
GlassParams BlendLook(const GlassParams& dark, const GlassParams& light, float amount);

inline bool PanelHasVisibleGlass(const GlassPanel& p)
{
    return p.shapes.empty() || std::ranges::any_of(p.shapes, [](const GlassShape& s) { return s.fade < 1.f; });
}

class PanelGlassHost {
public:
    enum class StepResult { Ok, Exit, Retry };

    struct RenderResult {
        StepResult status = StepResult::Ok;
        bool moving = false;
        bool gpuSubmitted = false;
    };

    using CreateRendererFn = std::function<std::unique_ptr<GlassRenderer>(const Gpu& gpu, HWND hwnd, int width, int height, bool desktop)>;
    using ShowOwnWindowsFn = std::function<bool(bool visible)>;

    PanelGlassHost(Gpu gpu, HMONITOR captureMonitor, HANDLE wakeEvent, HANDLE frameEvent, bool remote, bool debugCapturable, bool initialMayShowInCapture,
                   CreateRendererFn createRenderer, ShowOwnWindowsFn showOwnWindows);
    PanelGlassHost(const PanelGlassHost&) = delete;
    PanelGlassHost& operator=(const PanelGlassHost&) = delete;
    ~PanelGlassHost() = default;

    bool HasScreenPanelOnCaptureMonitor(const std::vector<GlassPanel>& panels) const;
    bool HasVisibleGlassScreenPanelOnCaptureMonitor(const std::vector<GlassPanel>& panels) const;
    bool HasAnyVisibleScreenPanel(const std::vector<GlassPanel>& panels) const;
    bool KeepFrame(ID3D11Texture2D* frame, bool hasScreenPanel, float sdrWhiteScale = 1.0f);
    ID3D11Texture2D* BackupFrame() const { return lastFrame_.get(); }
    float BackupSdrWhiteScale() const { return lastFrameSdrWhiteScale_; }
    void ReleaseBackupFrame()
    {
        lastFrame_ = nullptr;
        lastFrameSdrWhiteScale_ = 1.0f;
    }
    unsigned TakeBackupCopyCount();

    bool InkDue() const { return inkDue_; }
    bool AnyOwed() const;
    bool AnyCaptureRequiresPolling() const;
    bool AnyReadbackPending() const;
    void SetDesktopPaused(bool paused);
    bool HasActiveDesktopPanel() const { return hasActiveDesktopPanel_; }
    bool DesktopBackdropPending() const;
    void NoteOwnWindowsVisible(bool visible) { mayShowInCapture_ = visible; }

    RenderResult Render(const std::vector<GlassPanel>& panels, const Settings& settings, RECT monitorRect, float barScale, ID3D11Texture2D* source,
                        uint64_t tick, bool barKeepsOwnWindowsOut, float primarySdrWhiteScale = 1.0f);

private:
    struct PanelState {
        explicit PanelState(HWND owner) : hwnd(owner) {}
        ~PanelState() { ForgetGlass(hwnd); }
        PanelState(const PanelState&) = delete;
        PanelState& operator=(const PanelState&) = delete;
        HWND hwnd; // frame/ink records leave with the layer, including device resets
        std::unique_ptr<GlassRenderer> renderer;
        bool ready = false;   // presented once (the popup was told)
        unsigned shown = 0;   // GlassPanel::shown that `ready` was for
        unsigned presentedGen = 0;
        int ink = -1;         // ink last posted: 1 dark, 0 light, -1 none yet
        RECT window{};        // where it was last drawn: a moved panel is drawn again at once
        unsigned desktopVersion = 0; // a widget: the desktop picture its backdrop came from
        double inkSettleMs = -1e9;   // when the backdrop or luminance grid last changed
        bool inkOwed = false;        // its ink waits for the backdrop to settle
        // Presents of an animation, logged when it ends (smoothness checks).
        double burstStart = 0, burstLast = 0, burstGap = 0;
        int burstFrames = 0;
        int popPhase = 0; // 1 opening, -1 closing
        // Why it was drawn again, during the burst: moved or resized, a new desktop
        // picture, what is under it changed (readback), its parameters changed.
        int burstMoved = 0, burstDesktop = 0, burstReadback = 0, burstParams = 0;
        bool owed = false;      // a frame to draw once its last one is on screen (Ready), or at the next tick
        bool pendingFresh = false;
        double uncoveredSinceMs = 0.0;
        double readyStalledSinceMs = 0.0;
        unsigned stallRecreates = 0;
        double inkBackdropMs = -1e9;
        uint64_t drawnTick = 0; // the compositor frame it was last drawn in
        bool dark = false;
        std::optional<bool> glassDark; // 由背后画面决定的玻璃深浅，首次读到亮度前为空
        InkFade light;                 // 浅色玻璃的比例
        std::optional<Readback> readback; // 最近一次背后画面的亮度，文字颜色或材质改变时重新使用
        std::wstring inkTextColor;        // 上次计算时的文字颜色与材质
        Material inkMaterial;
        unsigned inkGen = 0; // 上次计算时的面板版本，卡片展开或收起后重新计算
        InkGrid grid;         // ink region by region (published for the popup)
        std::vector<GlassParams> params;
    };

    struct PanelCapture {
        std::unique_ptr<BackdropSource> source;
        winrt::com_ptr<ID3D11Texture2D> texture;
        RECT bounds{};
        RECT copyBounds{};
        double emptySinceMs = 0.0;
        float sdrWhiteScale = 1.0f;
        bool fresh = false;
        bool partialCopy = false;
    };

    StepResult SyncPanelCaptures(const std::vector<GlassPanel>& panels, bool barKeepsOwnWindowsOut, const std::wstring& widgetBackdrop);
    StepResult AcquirePanelCaptures(const std::vector<GlassPanel>& panels);
    StepResult SeedStaticSecondaryCapture(HMONITOR monitor, PanelCapture& extra, bool hasVisiblePanel);
    void FlushIdleBursts(double now);
    static void FinishBurst(PanelState& ps);
    StepResult RenderSinglePanel(const GlassPanel& p, const Settings& settings, RECT monitorRect, float barScale, ID3D11Texture2D* source,
                                 float primarySdrWhiteScale, uint64_t tick, double now, bool& moving, bool& gpuSubmitted);
    void UpdatePanelBackdrop(PanelState& ps, const GlassPanel& p, ID3D11Texture2D* source, float primarySdrWhiteScale, RECT monitorRect, double now, bool moved,
                             bool changed, bool& newDesktop, bool& moving, bool& gpuSubmitted);
    void UpdatePanelInk(PanelState& ps, const GlassPanel& p, const Settings& settings, float panelScale, int w, int h, double now, bool& changed, bool& under);
    void RecordPanelPresent(PanelState& ps, const GlassPanel& p, int w, int h, double now, double t0, double created, double t1, bool moved, bool newDesktop,
                            bool under, bool same);

    Gpu gpu_;
    HMONITOR captureMonitor_ = nullptr;
    HANDLE frameEvent_ = nullptr;
    bool remote_ = false;
    bool debugCapturable_ = false;
    bool mayShowInCapture_ = false;
    CreateRendererFn createRenderer_;
    ShowOwnWindowsFn showOwnWindows_;
    DesktopBackdrop desktop_;
    std::map<HWND, PanelState> panels_;
    std::map<HMONITOR, PanelCapture> panelCaptures_;
    winrt::com_ptr<ID3D11Texture2D> lastFrame_;
    float lastFrameSdrWhiteScale_ = 1.0f;
    double panelMovedMs_ = -1e9;
    double keptMs_ = -1e9;
    double slowLogged_ = -1e9;
    double heldLogged_ = -1e9;
    bool inkDue_ = false;
    bool desktopPaused_ = false;
    bool hasActiveDesktopPanel_ = false;
    unsigned backupCopyCount_ = 0;
    std::vector<GlassParams> gp_;
};

} // namespace atrium
