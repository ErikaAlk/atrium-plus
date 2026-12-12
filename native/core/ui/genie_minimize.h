// The genie effect, as macOS minimizes (setting genieMinimize): a window going down pours into its icon on
// the bar, its sides bending towards the icon while the picture slides down into it, the rows nearest the
// bar first; one the bar restores pours back out of its icon the same way and dissolves into the window.
// 为参与动画的 Dock 窗口预先关闭系统最小化过渡。前台窗口使用合成器快照；
// 缺少快照时从 DWM 窗口缩略图绘制同一条动画路径。台前调度管理的窗口由其自行处理。
#pragma once

#include "ui/surface.h"
#include "ui/window_snapshot.h"

#include <windows.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace atrium {

struct TaskItem;
struct GenieThumbnails;

class GenieMinimize {
public:
    // target: the icon of the window's app on a bar (screen px), else none; skip: a window another
    // animation owns.
    GenieMinimize(HINSTANCE instance, std::function<std::optional<RECT>(HWND)> target, std::function<bool(HWND)> skip);
    ~GenieMinimize();
    GenieMinimize(const GenieMinimize&) = delete;
    GenieMinimize& operator=(const GenieMinimize&) = delete;

    void SetEnabled(bool on);
    void UpdateTasks(const std::vector<TaskItem>& items);
    void Minimizing(HWND window); // EVENT_SYSTEM_MINIMIZESTART
    // The bar's click (TaskModel::SetWindowSteps): `minimize` runs once a fresh picture of the window is at
    // hand; `restore` runs when the window has poured back out of its icon. False: not for the genie.
    bool Minimize(HWND window, std::function<void()> minimize);
    bool Restore(HWND window, std::function<void()> restore);

private:
    static constexpr UINT_PTR kWatchTimer = 0x4751, kIdleTimer = 0x4752, kFreshTimer = 0x4753, kButtonTimer = 0x4754;
    static constexpr UINT kIdleMs = 4000; // 最后一次使用后保留动画图层的时间
    static RECT Frame(HWND h);

    struct Picture {
        std::shared_ptr<const WindowPicture> large;
        ULONGLONG taken = 0; // asked for or taken
        ULONGLONG lastSeen = 0;
        RECT frame{};        // where the window was, screen px
    };
    struct Flight {
        std::shared_ptr<const WindowPicture> picture;
        std::shared_ptr<GenieThumbnails> thumbnails;
        std::wstring key;
        RECT from{}, to{}; // screen px
        double startMs = 0; // 0: from its first frame on screen
        HWND window = nullptr;
        std::function<void()> restore; // set: out of the icon, then this
        bool restoreDue = false;
        bool restoreTransitions = false;
        bool pictureShown = false; // the picture taken from the thumbnail drawn once: the slices can go
    };
    void HandleMouseInput(HRAWINPUT handle);
    void ReceivePictures();
    void TrimPictures(HWND foreground);
    void Watch();                                              // kWatchTimer: the window in front, its picture, its animations
    void Release(HWND window, bool restoreTransitions = true); // its own animations back (unless another owner took it)
    void Hold(HWND window);                                    // its own animations off
    void PlaceFlights();
    void Prepare(HWND window);
    void PresentBeforeMinimize(HWND window);
    void DiscardPrepared();
    void Shutdown();
    void Launch(Flight f);
    bool SourceFor(Flight& flight);
    void CaptureThumbnail(Flight& flight); // a picture of the whole thumbnail, for the rest of the flight
    bool OpenHost(HWND window, GenieThumbnails& t); // 屏幕外窗口显示完整缩略图并请求截图；false：没有缩略图
    void Warm(); // 没有动画时，给一个缺少图片的最小化窗口截取缩略图
    void WarmBackground(ULONGLONG now); // 没有动画时，给一个缺少图片的后台窗口截图
    bool TakeHostPicture(WindowSnapshots::Result& result); // true: it was one of those
    void RunPending();            // the bar's minimize, its picture taken (or not in time)
    void RunRestores();           // flights out of the icon that have landed
    void Paint(Canvas& c);
    bool PaintOne(Canvas& c, Flight& f); // true: done
    void PaintFlight(Canvas& c, const Flight& f, float t, float alpha);

    Surface surface_; // over the screen while a window pours into the bar
    WindowSnapshots snapshots_;
    std::function<std::optional<RECT>(HWND)> target_;
    std::function<bool(HWND)> skip_;
    HINSTANCE instance_ = nullptr;
    bool enabled_ = false;
    HWINEVENTHOOK hook_ = nullptr;
    HWINEVENTHOOK foregroundHook_ = nullptr;
    HWND front_ = nullptr, held_ = nullptr; // the window in front; the one whose animations are off
    std::unordered_map<HWND, Picture> pictures_;
    std::unordered_set<HWND> armed_;
    std::vector<HWND> minimized_; // Dock 上已最小化的窗口
    std::shared_ptr<GenieThumbnails> warm_; // 正在截取的最小化窗口缩略图
    HWND warmWindow_ = nullptr;
    std::unordered_map<HWND, ULONGLONG> warmTried_; // 截取失败的时间，过一段时间再试
    std::vector<Flight> flights_;
    std::optional<Flight> prepared_;
    unsigned flightGen_ = 0;
    HWND pending_ = nullptr; // the bar's minimize, waiting for its picture
    std::function<void()> pendingMinimize_;
    double eventMs_ = 0; // when the last minimize came, for the log
};

} // namespace atrium
