#include "ui/genie_minimize.h"

#include "clock.h"
#include "log.h"
#include "shell/games.h"
#include "shell/task_model.h"
#include "ui/finder_minimize_message.h"

#include <dwmapi.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace atrium {

// A window with no picture of its own (minimized before it was in front, or before Atrium started) pours as
// slices of its compositor thumbnail at first. The compositor redraws each slice from the whole window, so these
// frames come slowly; meanwhile one whole thumbnail in a window off the screen is captured, and the flight goes on
// with that picture.
struct GenieThumbnails {
    std::vector<HTHUMBNAIL> rows;
    SIZE size{};
    HWND host = nullptr;          // off the screen: the whole thumbnail, to be captured
    HTHUMBNAIL hostThumbnail = nullptr;
    ULONGLONG asked = 0;          // when its capture was asked for
    void ReleaseHost()
    {
        if (hostThumbnail)
            DwmUnregisterThumbnail(hostThumbnail);
        if (host)
            DestroyWindow(host);
        hostThumbnail = nullptr;
        host = nullptr;
    }
    ~GenieThumbnails()
    {
        ReleaseHost();
        for (HTHUMBNAIL row : rows)
            DwmUnregisterThumbnail(row);
    }
};

namespace {

constexpr UINT WM_GENIE_PICTURE = WM_APP + 0x5E, WM_GENIE_RESTORE = WM_APP + 0x5F;
constexpr UINT_PTR kWatchTimer = 0x4751, kIdleTimer = 0x4752, kFreshTimer = 0x4753;
constexpr UINT_PTR kButtonTimer = 0x4754;
constexpr wchar_t kHostClass[] = L"AtriumGenieThumbnailHost";
constexpr UINT kWatchMs = 300;
constexpr ULONGLONG kRetryMs = 500;
constexpr size_t kBackgroundPictures = 8;
constexpr ULONGLONG kNearMs = 1500;      // the picture's age while the pointer is near the caption buttons
constexpr ULONGLONG kFarMs = 20000;      // 指针远离标题栏时降低刷新频率
constexpr int kLargeMax = 1600;          // the picture, at most this many px either way
constexpr UINT kIdleMs = 4000;          // the layer stays this long after it was last wanted
constexpr UINT kFreshMs = 180;           // the bar's minimize waits at most this long for a fresh picture
constexpr double kFlightMs = 560;
constexpr double kHoldMs = 90, kDissolveMs = 160; // out of the icon: the picture over the window, then fading
constexpr int kRows = 64;                // the picture poured as this many slices
constexpr ULONGLONG kWarmWaitMs = 3000;   // 最小化窗口的缩略图截取最多等待这么久
constexpr ULONGLONG kWarmRetryMs = 60000; // 截取失败的窗口隔这么久再试

GenieMinimize* g_genie = nullptr; // the one effect, for its hook

void Transitions(HWND h, bool on)
{
    const BOOL off = on ? FALSE : TRUE;
    DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof(off));
}

RECT Frame(HWND h)
{
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))))
        GetWindowRect(h, &r);
    return r;
}

// Dock 成员身份由调用者确认，自绘标题栏的应用同样能最小化。
bool Minimizable(HWND h)
{
    const LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
    return h && IsWindowVisible(h) && !IsIconic(h) && !(style & WS_CHILD);
}

float SmoothStep(float a, float b, float x)
{
    const float t = std::clamp((x - a) / (b - a), 0.f, 1.f);
    return t * t * (3 - 2 * t);
}

float Lerp(float a, float b, float t) { return a + (b - a) * t; }

// 最小化窗口还原后的位置（屏幕像素）；取不到时为空矩形。
RECT RestoredFrame(HWND window)
{
    WINDOWPLACEMENT placement{sizeof(placement)};
    if (!GetWindowPlacement(window, &placement))
        return {};
    MONITORINFO monitor{sizeof(monitor)};
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
        return {};
    RECT frame = placement.rcNormalPosition;
    if (placement.flags & WPF_RESTORETOMAXIMIZED)
        frame = monitor.rcWork;
    else if (!(GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW))
        OffsetRect(&frame, monitor.rcWork.left - monitor.rcMonitor.left, monitor.rcWork.top - monitor.rcMonitor.top);
    return frame;
}

} // namespace

GenieMinimize::GenieMinimize(HINSTANCE instance, std::function<std::optional<RECT>(HWND)> target, std::function<bool(HWND)> skip)
    : surface_(instance, L"Atrium Genie", false, 0, false, true),
      snapshots_(surface_.Hwnd(), WM_GENIE_PICTURE, WindowSnapshots::Source::Compositor),
      target_(std::move(target)),
      skip_(std::move(skip)),
      instance_(instance)
{
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = instance;
    wc.lpszClassName = kHostClass;
    if (!RegisterClassExW(&wc))
        winrt::throw_last_error();
    surface_.SetGlassless(true);
    surface_.SetRegionNone(); // over everything and out of the way until something pours
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM l, LRESULT&) {
        if (m == FinderWillMinimizeMessage()) {
            const HWND window = reinterpret_cast<HWND>(w);
            if (enabled_ && window && window == held_ && window == GetForegroundWindow())
                PresentBeforeMinimize(window);
            return true;
        }
        if (m == WM_INPUT && enabled_ && held_) {
            RAWINPUT input{};
            UINT size = sizeof(input);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) == sizeof(input) &&
                input.header.dwType == RIM_TYPEMOUSE) {
                const USHORT buttons = input.data.mouse.usButtonFlags;
                if (buttons & RI_MOUSE_LEFT_BUTTON_DOWN) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    const RECT r = Frame(held_);
                    const int edge = MulDiv(200, GetDpiForWindow(held_), 96);
                    if (GetForegroundWindow() == held_ && PtInRect(&r, pt) && pt.y - r.top < edge / 3 &&
                        (pt.x - r.left < edge || r.right - pt.x < edge)) {
                        Prepare(held_);
                    }
                }
                if ((buttons & RI_MOUSE_LEFT_BUTTON_UP) && prepared_)
                    SetTimer(surface_.Hwnd(), kButtonTimer, 100, nullptr);
            }
            return false;
        }
        if (m == WM_TIMER && w == kButtonTimer) {
            DiscardPrepared();
        } else if (m == WM_TIMER && w == kWatchTimer) {
            Watch();
            Warm();
        } else if (m == WM_TIMER && w == kIdleTimer) {
            KillTimer(surface_.Hwnd(), kIdleTimer);
            if (flights_.empty() && !prepared_)
                surface_.Hide(false); // idle for a while: its buffers go
        } else if (m == WM_TIMER && w == kFreshTimer) {
            RunPending();
        } else if (m == WM_GENIE_RESTORE) {
            RunRestores();
        } else if (m == WM_GENIE_PICTURE) {
            for (WindowSnapshots::Result& r : snapshots_.Take())
                if (TakeHostPicture(r)) {
                    continue;
                } else if (r.large.ok && pictures_.contains(r.window)) {
                    pictures_[r.window].large = std::make_shared<const WindowPicture>(std::move(r.large));
                    if (r.window == pending_)
                        RunPending();
                    else if (r.window == front_ && Minimizable(r.window) && target_(r.window) && !(skip_ && skip_(r.window)))
                        Hold(r.window);
                }
        } else {
            return false;
        }
        return true;
    };
}

GenieMinimize::~GenieMinimize()
{
    SetEnabled(false);
    Shutdown();
}

void GenieMinimize::Shutdown()
{
    DiscardPrepared();
    if (g_genie == this)
        g_genie = nullptr;
    if (hook_)
        UnhookWinEvent(hook_);
    if (foregroundHook_)
        UnhookWinEvent(foregroundHook_);
    foregroundHook_ = nullptr;
    hook_ = nullptr;
    KillTimer(surface_.Hwnd(), kWatchTimer);
    KillTimer(surface_.Hwnd(), kIdleTimer);
    RunPending();
    for (HWND h : armed_)
        if (IsWindow(h) && !(skip_ && skip_(h)))
            Transitions(h, true);
    armed_.clear();
    Release(held_, !(skip_ && skip_(held_)));
    for (Flight& f : flights_) {
        if (f.restore && IsWindow(f.window))
            std::exchange(f.restore, nullptr)();
        surface_.ForgetImage(f.key);
        if (f.window && f.window != held_ && !(skip_ && skip_(f.window)) && IsWindow(f.window))
            Transitions(f.window, true);
    }
    flights_.clear();
    pictures_.clear();
    warm_.reset();
    warmWindow_ = nullptr;
    warmTried_.clear();
    minimized_.clear();
    front_ = nullptr;
    surface_.SetRegionNone();
    surface_.Hide(false);
}

void GenieMinimize::SetEnabled(bool on)
{
    if (on == enabled_)
        return;
    enabled_ = on;
    RAWINPUTDEVICE mouse{1, 2, DWORD(on ? RIDEV_INPUTSINK : RIDEV_REMOVE), on ? surface_.Hwnd() : nullptr};
    RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
    if (on) {
        g_genie = this;
        hook_ = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZESTART, nullptr,
                                [](HWINEVENTHOOK, DWORD, HWND h, LONG object, LONG, DWORD, DWORD) {
                                    if (object == OBJID_WINDOW && g_genie)
                                        g_genie->Minimizing(h);
                                }, 0, 0,
                                WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        foregroundHook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                          [](HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
                                              if (g_genie)
                                                  g_genie->Watch();
                                          }, 0, 0, WINEVENT_OUTOFCONTEXT);
        SetTimer(surface_.Hwnd(), kWatchTimer, kWatchMs, nullptr);
        Watch();
    } else {
        Shutdown();
    }
    Log(L"genie: %s", on ? L"on" : L"off");
}

void GenieMinimize::Release(HWND window, bool restoreTransitions)
{
    if (window && window == held_) {
        if (restoreTransitions && !armed_.contains(window) && IsWindow(window))
            Transitions(window, true);
        held_ = nullptr;
    }
}

void GenieMinimize::UpdateTasks(const std::vector<TaskItem>& items)
{
    if (!enabled_)
        return;
    std::unordered_set<HWND> next;
    minimized_.clear();
    for (const TaskItem& item : items)
        for (HWND h : item.windows) {
            if (IsWindow(h) && IsIconic(h) && !(skip_ && skip_(h)) && target_(h) && !IsGameWindow(h))
                minimized_.push_back(h);
            if (!Minimizable(h) || (skip_ && skip_(h)) || !target_(h) || IsGameWindow(h))
                continue;
            next.insert(h);
            if (!armed_.contains(h))
                Transitions(h, false);
        }
    for (HWND h : armed_)
        if (!next.contains(h) && IsWindow(h) && !(skip_ && skip_(h)))
            Transitions(h, true);
    armed_ = std::move(next);
}

void GenieMinimize::Hold(HWND window)
{
    if (window == held_)
        return;
    Release(held_);
    Transitions(window, false);
    held_ = window;
}

void GenieMinimize::DiscardPrepared()
{
    KillTimer(surface_.Hwnd(), kButtonTimer);
    if (!prepared_)
        return;
    surface_.SetRegionNone();
    surface_.ForgetImage(prepared_->key);
    prepared_.reset();
    SetTimer(surface_.Hwnd(), kIdleTimer, kIdleMs, nullptr);
}

void GenieMinimize::Prepare(HWND window)
{
    if (!flights_.empty() || prepared_)
        return;
    auto it = pictures_.find(window);
    const auto icon = target_(window);
    if (it == pictures_.end() || !it->second.large || !icon)
        return;
    Flight f;
    f.window = window;
    f.from = Frame(window);
    f.to = *icon;
    f.picture = it->second.large;
    f.key = L"genie|" + std::to_wstring(++flightGen_);
    prepared_ = std::move(f);
    RECT bounds{};
    UnionRect(&bounds, &prepared_->from, &prepared_->to);
    // 预绘制首帧时保持空裁剪区域，避免透明窗口把动画图像当作模糊背景。
    surface_.SetRegionNone();
    surface_.Show(bounds, false, POINT{bounds.left, bounds.top}, false, window);
}

void GenieMinimize::PlaceFlights()
{
    RECT bounds{};
    for (const Flight& g : flights_) {
        UnionRect(&bounds, &bounds, &g.from);
        UnionRect(&bounds, &bounds, &g.to);
    }
    if (!surface_.Visible()) {
        surface_.Show(bounds, false, POINT{bounds.left, bounds.top}, false);
    } else {
        const RECT now = surface_.Rect();
        if (!EqualRect(&now, &bounds))
            surface_.Move(bounds);
    }
    SetTimer(surface_.Hwnd(), kIdleTimer, kIdleMs, nullptr);
}

void GenieMinimize::PresentBeforeMinimize(HWND window)
{
    Prepare(window);
    if (!prepared_ || prepared_->window != window)
        return;
    KillTimer(surface_.Hwnd(), kButtonTimer);
    const RECT frame = prepared_->from;
    wchar_t name[64]{};
    GetClassNameW(window, name, int(std::size(name)));
    if (!wcscmp(name, L"AtriumFinderWindow")) {
        auto visible = std::make_shared<WindowPicture>(*prepared_->picture);
        if (CopyVisibleFinderColors(window, frame, *visible)) {
            prepared_->picture = visible;
            pictures_[window].large = std::move(visible);
            surface_.ForgetImage(prepared_->key);
        }
    }
    const RECT origin = surface_.Rect();
    const float scale = surface_.Scale();
    SetWindowPos(surface_.Hwnd(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
    surface_.SetRegion(D2D1::RectF((frame.left-origin.left)/scale, (frame.top-origin.top)/scale,
                                   (frame.right-origin.left)/scale, (frame.bottom-origin.top)/scale));
    surface_.Invalidate();
    DwmFlush();
    SetTimer(surface_.Hwnd(), kButtonTimer, 300, nullptr);
}

// The window in front: its picture kept fresh, and its own minimize animation off once there is one.
void GenieMinimize::Watch()
{
    if (pending_)
        return;
    HWND fg = GetForegroundWindow();
    HWND root = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
    if (root && !target_(root))
        root = GetAncestor(root, GA_ROOTOWNER);
    DWORD pid = 0;
    if (root)
        GetWindowThreadProcessId(root, &pid);
    if (pid == GetCurrentProcessId() || !Minimizable(root) || !target_(root) || (skip_ && skip_(root)) || IsGameWindow(root))
        root = nullptr;
    const ULONGLONG now = GetTickCount64();
    if (root != front_) {
        if (prepared_ && !IsIconic(prepared_->window))
            DiscardPrepared();
        Release(held_, !(skip_ && skip_(held_)));
        front_ = root;
        if (root)
            pictures_[root].taken = 0;
    }
    const auto inFlight = [&](HWND h) { return std::ranges::any_of(flights_, [h](const Flight& f) { return f.window == h; }); };
    std::erase_if(pictures_, [](const auto& kv) { return !IsWindow(kv.first); });
    // 给刚离开前台的窗口保留图像，异步最小化通知可能晚于前台切换。
    if (pictures_.size() > kBackgroundPictures) {
        size_t background = 0;
        auto oldest = pictures_.end();
        for (auto it = pictures_.begin(); it != pictures_.end(); ++it) {
            if (it->first == root || IsIconic(it->first) || inFlight(it->first))
                continue;
            ++background;
            if (oldest == pictures_.end() || it->second.lastSeen < oldest->second.lastSeen)
                oldest = it;
        }
        if (background > kBackgroundPictures)
            pictures_.erase(oldest);
    }
    if (!root)
        return;
    if (prepared_ && prepared_->window == root) {
        const RECT nowFrame = Frame(root);
        if (!EqualRect(&nowFrame, &prepared_->from))
            DiscardPrepared();
    }
    Picture& p = pictures_[root];
    p.lastSeen = now;
    p.frame = Frame(root);
    Hold(root);
    POINT pt{};
    GetCursorPos(&pt);
    const float s = float(GetDpiForWindow(root)) / 96.f;
    const RECT& r = p.frame;
    const bool atButtons = PtInRect(&r, pt) && pt.y < r.top + LONG(56 * s) &&
                           (pt.x < r.left + LONG(200 * s) || pt.x > r.right - LONG(200 * s));
    if (atButtons && held_ == root && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000))
        Prepare(root);
    else if (!atButtons && prepared_)
        DiscardPrepared();
    if (p.taken && now - p.taken < (p.large ? (atButtons ? kNearMs : kFarMs) : kRetryMs))
        return;
    p.taken = now;
    snapshots_.Request(root, 64, 64, 0, kLargeMax);
}

void GenieMinimize::Minimizing(HWND window)
{
    if (!enabled_ || !window || IsGameWindow(window))
        return;
    if (skip_ && skip_(window)) {
        Release(window, false);
        front_ = nullptr;
        return;
    }
    eventMs_ = ClockMs();
    const std::optional<RECT> to = target_ ? target_(window) : std::nullopt;
    if (armed_.erase(window))
        Transitions(window, true);
    Release(window); // down now: restoring it is Windows' own unless the bar restores it
    if (front_ == window)
        front_ = nullptr;
    if (!to)
        return;
    Flight f;
    f.to = *to;
    f.window = window;
    if (!SourceFor(f))
        return;
    Launch(std::move(f));
}

bool GenieMinimize::Minimize(HWND window, std::function<void()> minimize)
{
    if (!enabled_ || !Minimizable(window) || (skip_ && skip_(window)) || IsGameWindow(window) || !target_ || !target_(window))
        return false;
    if (pending_ == window)
        return true;
    if (pending_)
        RunPending();
    Picture& p = pictures_[window];
    p.frame = Frame(window);
    p.taken = GetTickCount64();
    Hold(window);
    front_ = window;
    pending_ = window;
    pendingMinimize_ = std::move(minimize);
    snapshots_.Request(window, 64, 64, 0, kLargeMax);
    // 首次捕获可能需要等合成器交付首帧；已有图像时仍使用较短的期限。
    SetTimer(surface_.Hwnd(), kFreshTimer, p.large ? kFreshMs : UINT(kRetryMs), nullptr);
    return true;
}

void GenieMinimize::RunPending()
{
    KillTimer(surface_.Hwnd(), kFreshTimer);
    const HWND window = std::exchange(pending_, nullptr);
    std::function<void()> minimize = std::exchange(pendingMinimize_, nullptr);
    if (!window || !minimize)
        return;
    const auto it = pictures_.find(window);
    if (enabled_ && it != pictures_.end() && it->second.large)
        PresentBeforeMinimize(window);
    minimize();
}

bool GenieMinimize::Restore(HWND window, std::function<void()> restore)
{
    if (!enabled_ || (skip_ && skip_(window)))
        return false;
    if (std::ranges::any_of(flights_, [window](const Flight& f) { return f.window == window && f.restore; }))
        return true;
    const std::optional<RECT> to = target_ ? target_(window) : std::nullopt;
    if (!to || IsGameWindow(window))
        return false;
    Flight f;
    f.to = *to;
    f.window = window;
    if (!SourceFor(f))
        return false;
    f.restore = std::move(restore);
    eventMs_ = ClockMs();
    Launch(std::move(f));
    return true;
}

bool GenieMinimize::SourceFor(Flight& f)
{
    auto it = pictures_.find(f.window);
    if (it != pictures_.end()) {
        f.from = it->second.frame;
        f.picture = it->second.large;
    }
    if (IsRectEmpty(&f.from))
        f.from = RestoredFrame(f.window);
    if (IsRectEmpty(&f.from))
        return false;
    if (f.picture)
        return true;
    // 即使程序启动时窗口已经最小化，DWM 仍持有任务预览使用的窗口内容。
    f.thumbnails = std::make_shared<GenieThumbnails>();
    for (int i = 0; i < kRows; ++i) {
        HTHUMBNAIL row{};
        HRESULT hr = DwmRegisterThumbnail(surface_.Hwnd(), f.window, &row);
        if (FAILED(hr)) {
            Log(L"genie: thumbnail registration failed %08lx", hr);
            return false;
        }
        f.thumbnails->rows.push_back(row);
        if (!i && (FAILED(DwmQueryThumbnailSourceSize(row, &f.thumbnails->size)) ||
                   f.thumbnails->size.cx <= 0 || f.thumbnails->size.cy <= 0))
            return false;
    }
    Log(L"genie: compositor thumbnail %ldx%ld", f.thumbnails->size.cx, f.thumbnails->size.cy);
    CaptureThumbnail(f);
    return true;
}

void GenieMinimize::CaptureThumbnail(Flight& f)
{
    if (!OpenHost(f.window, *f.thumbnails))
        Log(L"genie: no thumbnail of the window for its picture");
}

bool GenieMinimize::OpenHost(HWND window, GenieThumbnails& t)
{
    t.host = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kHostClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance_, nullptr);
    if (!t.host)
        winrt::throw_last_error();
    const HRESULT hr = DwmRegisterThumbnail(t.host, window, &t.hostThumbnail);
    SIZE size{};
    if (FAILED(hr) || FAILED(DwmQueryThumbnailSourceSize(t.hostThumbnail, &size)) || size.cx <= 0 || size.cy <= 0) {
        if (FAILED(hr))
            t.hostThumbnail = nullptr;
        t.ReleaseHost();
        return false;
    }
    // Left of and above every screen: composed, and captured, but never seen.
    const int x = GetSystemMetrics(SM_XVIRTUALSCREEN) - size.cx - 64, y = GetSystemMetrics(SM_YVIRTUALSCREEN) - size.cy - 64;
    SetWindowPos(t.host, nullptr, x, y, size.cx, size.cy, SWP_NOZORDER | SWP_NOACTIVATE);
    // The picture's corners are the window's own: the capture rounds them as the host's.
    DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_DEFAULT;
    WINDOWPLACEMENT placement{sizeof(placement)};
    if (GetWindowPlacement(window, &placement) && (placement.flags & WPF_RESTORETOMAXIMIZED))
        corner = DWMWCP_DONOTROUND;
    else
        DwmGetWindowAttribute(window, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    DwmSetWindowAttribute(t.host, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    DWM_THUMBNAIL_PROPERTIES whole{};
    whole.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY | DWM_TNP_VISIBLE;
    whole.rcDestination = {0, 0, size.cx, size.cy};
    whole.opacity = 255;
    whole.fVisible = TRUE;
    winrt::check_hresult(DwmUpdateThumbnailProperties(t.hostThumbnail, &whole));
    ShowWindow(t.host, SW_SHOWNOACTIVATE);
    t.asked = GetTickCount64();
    snapshots_.Request(t.host, 64, 64, 0, kLargeMax);
    return true;
}

// Atrium 启动前就已最小化的窗口没有图片：没有动画时逐个从缩略图截取，还原时直接用图片绘制。
void GenieMinimize::Warm()
{
    const ULONGLONG now = GetTickCount64();
    if (warm_) {
        if (now - warm_->asked < kWarmWaitMs)
            return;
        Log(L"genie: no picture of a minimized window from its thumbnail in %llu ms", now - warm_->asked);
        warmTried_[warmWindow_] = now;
        warm_.reset();
        warmWindow_ = nullptr;
    }
    if (!flights_.empty() || prepared_ || pending_)
        return;
    std::erase_if(warmTried_, [](const auto& kv) { return !IsWindow(kv.first); });
    for (HWND h : minimized_) {
        if (!IsWindow(h) || !IsIconic(h))
            continue;
        if (const auto it = pictures_.find(h); it != pictures_.end() && it->second.large)
            continue;
        if (const auto it = warmTried_.find(h); it != warmTried_.end() && now - it->second < kWarmRetryMs)
            continue;
        auto t = std::make_shared<GenieThumbnails>();
        if (!OpenHost(h, *t)) {
            warmTried_[h] = now;
            continue;
        }
        warm_ = std::move(t);
        warmWindow_ = h;
        return;
    }
    WarmBackground(now);
}

// 从未到过前台的后台窗口没有图片，被最小化时只能用 64 条 DWM 缩略图绘制（首帧晚约 20 ms，期间掉帧）。
// 没有动画时逐个给这些窗口截图；已有图片的后台窗口跟随当前位置，尺寸变了就重新截图。后台图片总数仍以
// kBackgroundPictures 为上限。
void GenieMinimize::WarmBackground(ULONGLONG now)
{
    size_t background = 0;
    for (const auto& [h, p] : pictures_)
        if (h != front_ && IsWindow(h) && !IsIconic(h))
            ++background;
    HWND next = nullptr;
    for (HWND h : armed_) {
        if (h == front_ || !IsWindow(h) || IsIconic(h) || !IsWindowVisible(h))
            continue;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
            continue;
        const auto it = pictures_.find(h);
        if (it != pictures_.end() && it->second.large) {
            Picture& p = it->second;
            const RECT frame = Frame(h);
            const bool resized = frame.right - frame.left != p.frame.right - p.frame.left || frame.bottom - frame.top != p.frame.bottom - p.frame.top;
            if (!resized)
                p.frame = frame;
            else if (!next && now - p.taken >= kRetryMs)
                next = h; // 截图请求时记下新位置
            continue;
        }
        if (it != pictures_.end() ? (it->second.taken && now - it->second.taken < kWarmRetryMs) : background >= kBackgroundPictures)
            continue;
        if (!next)
            next = h;
    }
    if (!next)
        return;
    Picture& p = pictures_[next];
    p.taken = now;
    p.frame = Frame(next);
    snapshots_.Request(next, 64, 64, 0, kLargeMax);
}

bool GenieMinimize::TakeHostPicture(WindowSnapshots::Result& r)
{
    if (warm_ && warm_->host == r.window) {
        const HWND window = std::exchange(warmWindow_, nullptr);
        const ULONGLONG ms = GetTickCount64() - warm_->asked;
        warm_.reset();
        if (!r.large.ok || !IsWindow(window) || !IsIconic(window)) {
            warmTried_[window] = GetTickCount64();
            Log(L"genie: no picture of a minimized window from its thumbnail (%llu ms)", ms);
            return true;
        }
        Picture& p = pictures_[window];
        if (!p.large) {
            p.large = std::make_shared<const WindowPicture>(std::move(r.large));
            p.frame = RestoredFrame(window);
        }
        Log(L"genie: picture of a minimized window from its thumbnail in %llu ms (%dx%d)", ms, p.large->width, p.large->height);
        return true;
    }
    const auto it = std::ranges::find_if(flights_, [&](const Flight& f) { return f.thumbnails && f.thumbnails->host == r.window; });
    if (it == flights_.end())
        return false;
    Flight& f = *it;
    const ULONGLONG ms = GetTickCount64() - f.thumbnails->asked;
    f.thumbnails->ReleaseHost();
    if (!r.large.ok) {
        Log(L"genie: the thumbnail's capture failed after %llu ms", ms);
        return true;
    }
    f.picture = std::make_shared<const WindowPicture>(std::move(r.large));
    // Kept like a picture taken in front: the window's next flight has it from the start.
    Picture& p = pictures_[f.window];
    p.large = f.picture;
    p.frame = f.from;
    Log(L"genie: picture from the thumbnail in %llu ms", ms);
    return true;
}

void GenieMinimize::Launch(Flight f)
{
    if (prepared_ && prepared_->window == f.window && !f.restore) {
        f = std::move(*prepared_);
        prepared_.reset();
        KillTimer(surface_.Hwnd(), kButtonTimer);
    } else {
        DiscardPrepared();
        f.key = L"genie|" + std::to_wstring(++flightGen_);
    }
    flights_.push_back(std::move(f));
    PlaceFlights();
    SetWindowPos(surface_.Hwnd(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
    // On screen (and in the way of clicks) only where the flights go, while they do.
    const RECT origin = surface_.Rect();
    const float s = surface_.Scale();
    const float maxW = float(origin.right - origin.left) / s, maxH = float(origin.bottom - origin.top) / s;
    D2D1_RECT_F area = D2D1::RectF(1e9f, 1e9f, -1e9f, -1e9f);
    for (const Flight& g : flights_)
        for (const RECT& r : {g.from, g.to})
            area = D2D1::RectF(std::min(area.left, float(r.left - origin.left) / s), std::min(area.top, float(r.top - origin.top) / s),
                               std::max(area.right, float(r.right - origin.left) / s), std::max(area.bottom, float(r.bottom - origin.top) / s));
    area =
        D2D1::RectF(std::clamp(area.left, 0.f, maxW), std::clamp(area.top, 0.f, maxH), std::clamp(area.right, 0.f, maxW), std::clamp(area.bottom, 0.f, maxH));
    if (area.right > area.left && area.bottom > area.top)
        surface_.SetRegion(area);
    else
        surface_.SetRegionNone();
    surface_.Invalidate();
}

// Out of the icon and landed: the window comes back under its picture, without an animation of its own.
void GenieMinimize::RunRestores()
{
    struct Due {
        HWND window = nullptr;
        std::function<void()> restore;
    };
    std::vector<Due> due;
    for (Flight& f : flights_)
        if (f.restoreDue && f.restore) {
            f.restoreTransitions = true;
            due.push_back({f.window, std::exchange(f.restore, nullptr)});
        }
    for (Due& d : due) {
        if (IsWindow(d.window))
            Transitions(d.window, false);
        const double began = ClockMs();
        d.restore();
        if (const double took = ClockMs() - began; took > 8)
            Log(L"genie: restoring the window held the effect up %.0f ms", took);
    }
}

void GenieMinimize::Paint(Canvas& c)
{
    if (prepared_) {
        PaintFlight(c, *prepared_, 0, 1);
        return;
    }
    for (auto it = flights_.begin(); it != flights_.end();) {
        if (PaintOne(c, *it)) {
            if (it->restoreTransitions && it->window != held_ && !armed_.contains(it->window) && !(skip_ && skip_(it->window)) && IsWindow(it->window))
                Transitions(it->window, true);
            surface_.ForgetImage(it->key);
            it = flights_.erase(it);
        } else {
            ++it;
        }
    }
    if (!flights_.empty()) {
        c.Continue();
    } else {
        surface_.SetRegionNone();
        SetTimer(surface_.Hwnd(), kIdleTimer, kIdleMs, nullptr);
    }
}

// One flight's frame: into the icon over kFlightMs; out of it the same way backwards, then the picture held
// over the restored window while it draws, then fading into it.
bool GenieMinimize::PaintOne(Canvas& c, Flight& f)
{
    // The picture is drawn with the slices for one frame, then the slices go.
    if (f.pictureShown && f.thumbnails)
        f.thumbnails.reset();
    if (f.picture && f.thumbnails)
        f.pictureShown = true;
    if (f.startMs <= 0) {
        f.startMs = c.now; // time runs from the first frame on screen: no jump at the start
        Log(L"genie: %s, first frame %.0f ms after it began", f.restore ? L"restore" : L"minimize", c.now - eventMs_);
    }
    const double ms = c.now - f.startMs;
    const float t = float(std::clamp(ms / kFlightMs, 0.0, 1.0));
    if (!f.restore && !f.restoreDue) {
        PaintFlight(c, f, t, 1);
        return t >= 1;
    }
    if (t >= 1 && !f.restoreDue) {
        f.restoreDue = true;
        PostMessageW(surface_.Hwnd(), WM_GENIE_RESTORE, 0, 0);
    }
    const float fade = 1 - SmoothStep(float(kFlightMs + kHoldMs), float(kFlightMs + kHoldMs + kDissolveMs), float(ms));
    PaintFlight(c, f, 1 - t, fade);
    return ms >= kFlightMs + kHoldMs + kDissolveMs && !f.restore;
}

// The picture in kRows slices across the way to the icon ("along"). In the frame where the icon lies
// ahead, a slice at v (0 the far side, 1 the near) slides from its place to the icon's line, the near
// ones first; at any point of the way the two sides bend from the window's towards the icon's, more as
// the pour goes on, along an S curve.
void GenieMinimize::PaintFlight(Canvas& c, const Flight& f, float t, float alpha)
{
    const RECT origin = surface_.Rect();
    auto dip = [&](LONG v, LONG o) { return float(v - o) / c.scale; };
    const D2D1_RECT_F w =
        D2D1::RectF(dip(f.from.left, origin.left), dip(f.from.top, origin.top), dip(f.from.right, origin.left), dip(f.from.bottom, origin.top));
    const D2D1_RECT_F ic = D2D1::RectF(dip(f.to.left, origin.left), dip(f.to.top, origin.top), dip(f.to.right, origin.left), dip(f.to.bottom, origin.top));
    const float wcx = (w.left + w.right) / 2, wcy = (w.top + w.bottom) / 2, icx = (ic.left + ic.right) / 2, icy = (ic.top + ic.bottom) / 2;
    // Which way: towards the bar's side the icon lies on.
    const bool vertical = std::abs(icy - wcy) * (w.right - w.left) >= std::abs(icx - wcx) * (w.bottom - w.top);
    const float sign = vertical ? (icy >= wcy ? 1.f : -1.f) : (icx >= wcx ? 1.f : -1.f);
    // The frame: a along the way (growing towards the icon), b across it.
    const float a0 = vertical ? (sign > 0 ? w.top : -w.bottom) : (sign > 0 ? w.left : -w.right);
    const float a1 = vertical ? (sign > 0 ? w.bottom : -w.top) : (sign > 0 ? w.right : -w.left);
    const float b0 = vertical ? w.left : w.top, b1 = vertical ? w.right : w.bottom;
    const float aEnd = vertical ? sign * icy : sign * icx;
    const float iconHalf = 0.35f * (vertical ? ic.right - ic.left : ic.bottom - ic.top), iconMid = vertical ? icx : icy;
    const float bend = SmoothStep(0.f, 0.42f, t), slide = SmoothStep(0.12f, 1.f, t);
    auto along = [&](float v) {
        constexpr float kLead = 0.9f; // how far ahead the near rows go
        const float s = std::clamp(slide * (1 + kLead) - (1 - v) * kLead, 0.f, 1.f);
        return Lerp(a0 + v * (a1 - a0), aEnd, s * s * (3 - 2 * s));
    };
    auto sides = [&](float a, float& lo, float& hi) {
        const float u = std::clamp((a - a0) / std::max(1.f, aEnd - a0), 0.f, 1.f), k = bend * SmoothStep(0.f, 1.f, u);
        lo = Lerp(b0, iconMid - iconHalf, k);
        hi = Lerp(b1, iconMid + iconHalf, k);
    };
    const float opacity = alpha;
    if (opacity <= 0.002f && f.picture && !f.thumbnails)
        return;
    POINT clientOrigin{origin.left, origin.top};
    if (f.thumbnails)
        ScreenToClient(surface_.Hwnd(), &clientOrigin);
    // The rows from s0 to s1 (0 the source's top or left) of a source pw x ph, pad px in.
    auto source = [&](float pw, float ph, float pad, float s0, float s1) {
        return vertical ? D2D1::RectF(pad, pad + s0 * ph, pad + pw, pad + s1 * ph) : D2D1::RectF(pad + s0 * pw, pad, pad + s1 * pw, pad + ph);
    };
    for (int i = 0; i < kRows; ++i) {
        const float v0 = float(i) / kRows, v1 = float(i + 1) / kRows;
        const float p0 = along(v0), p1 = along(v1) + 0.5f; // a hair over the next: no seams
        const bool shown = p1 - p0 >= 0.55f;
        if (!shown && !f.thumbnails)
            continue;
        float lo0 = 0, hi0 = 0, lo1 = 0, hi1 = 0;
        sides(p0, lo0, hi0);
        sides(p1, lo1, hi1);
        // Back to the screen: the slice's corners for its source's top left, top right, bottom right, bottom
        // left; its source rows (far side v = 0) in the picture.
        const float s0 = sign > 0 ? v0 : 1 - v1, s1 = sign > 0 ? v1 : 1 - v0;
        const float y0 = sign * p0, y1 = sign * p1; // the far end and the near end, on the screen's axis
        // The source's top is the slice's far end when the icon is below (or right), its near end when above.
        std::array<D2D1_POINT_2F, 4> quad{};
        if (vertical)
            quad = sign > 0 ? std::array{D2D1::Point2F(lo0, y0), D2D1::Point2F(hi0, y0), D2D1::Point2F(hi1, y1), D2D1::Point2F(lo1, y1)} :
                              std::array{D2D1::Point2F(lo1, y1), D2D1::Point2F(hi1, y1), D2D1::Point2F(hi0, y0), D2D1::Point2F(lo0, y0)};
        else
            quad = sign > 0 ? std::array{D2D1::Point2F(y0, lo0), D2D1::Point2F(y1, lo1), D2D1::Point2F(y1, hi1), D2D1::Point2F(y0, hi0)} :
                              std::array{D2D1::Point2F(y1, lo1), D2D1::Point2F(y0, lo0), D2D1::Point2F(y0, hi0), D2D1::Point2F(y1, hi1)};
        if (f.picture && shown)
            c.ImageQuad(f.key, f.picture->image, source(float(f.picture->width), float(f.picture->height), float(kPicturePad), s0, s1), quad, opacity);
        if (f.thumbnails) {
            const D2D1_RECT_F src = source(float(f.thumbnails->size.cx), float(f.thumbnails->size.cy), 0, s0, s1);
            DWM_THUMBNAIL_PROPERTIES part{};
            part.dwFlags = DWM_TNP_RECTSOURCE | DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY | DWM_TNP_VISIBLE;
            part.rcSource = {LONG(std::lround(src.left)), LONG(std::lround(src.top)),
                             LONG(std::lround(src.right)), LONG(std::lround(src.bottom))};
            part.rcDestination = {LONG(std::lround(quad[0].x * c.scale)), LONG(std::lround(quad[0].y * c.scale)),
                                  LONG(std::lround(quad[2].x * c.scale)), LONG(std::lround(quad[2].y * c.scale))};
            OffsetRect(&part.rcDestination, clientOrigin.x, clientOrigin.y);
            part.opacity = BYTE(std::lround(255 * opacity));
            part.fVisible = shown && part.opacity && !IsRectEmpty(&part.rcDestination) && !IsRectEmpty(&part.rcSource);
            if (!part.fVisible)
                part.dwFlags = DWM_TNP_VISIBLE;
            DwmUpdateThumbnailProperties(f.thumbnails->rows[i], &part);
        }
    }
}

} // namespace atrium
