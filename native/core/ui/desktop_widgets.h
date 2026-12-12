// Desktop widgets after macOS's (Sonoma and later): pieces of the bar's glass
// on the desktop, in a grid on the selected desktop display whose halves hug its edges. They
// stand just above the desktop, under every window, always clear glass with
// its ink and a few of macOS's colours (widget_faces). Widgets never become
// topmost. Drag one to move it (it snaps to the
// grid), or by its bottom corner to resize it; right-click for its sizes, to
// remove it or to add another. Notes and reminders take typing (the input
// method too) after a click. The layout and the widgets' content are saved in
// %LOCALAPPDATA%\Atrium\widgets.json.
#pragma once

#include "bar_edge.h"
#include "ui/glass_menu.h"
#include "ui/widget_faces.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace atrium {

struct WidgetStackPlan;

// 整份布局通过检查后才可编辑。无法读取时返回 nullopt，避免后续保存覆盖原文件。
struct WidgetPlacement {
    WidgetKind kind;
    WidgetSize size;
    int col, row;
    WidgetContent content;
};

std::optional<std::vector<WidgetPlacement>> ReadWidgetLayout(const std::wstring& path);
std::optional<std::vector<WidgetPlacement>> ParseWidgetLayout(const std::wstring& text);

enum class WidgetAddResult { Disabled, Added, NoRoom, Unreadable, SaveFailed };

// 草稿与窗口分开保存。关闭小组件时可以释放全部窗口和图像。
class WidgetLayoutStore {
public:
    WidgetLayoutStore();
    explicit WidgetLayoutStore(std::wstring path) : path_(std::move(path)), draftPath_(path_ + L".pending") {}
    std::optional<std::vector<WidgetPlacement>> Load();
    [[nodiscard]] bool Save(std::wstring layout);
    [[nodiscard]] bool SaveAddition(const std::wstring& layout);
    [[nodiscard]] bool Retry();
    bool Pending() const { return !pending_.empty(); }
    bool Durable() const { return durable_; }
    const std::wstring& Path() const { return path_; }
    const std::wstring& DraftPath() const { return draftPath_; }

private:
    bool ReadDraft(const std::wstring& content);
    bool WriteDraft();
    const std::wstring path_, draftPath_;
    std::wstring original_, pending_, draft_;
    bool loaded_ = false, durable_ = false;
};

// The monitor and its DPI are sampled together, once per layout or gesture step.
struct WidgetGrid {
    static constexpr float kMargin = 24, kStep = kWidgetCell + kWidgetGap;
    RECT work;
    float scale;
    bool onRight;
    int cols, rows;

    WidgetGrid(RECT area, float dpiScale, BarEdge edge, bool right) : work(area), scale(dpiScale), onRight(right)
    {
        const LONG room = LONG(std::lround(90 * scale));
        switch (edge) {
        case BarEdge::Top: work.top = std::min(work.bottom, work.top + room); break;
        case BarEdge::Left: work.left = std::min(work.right, work.left + room); break;
        case BarEdge::Right: work.right = std::max(work.left, work.right - room); break;
        default: work.bottom = std::max(work.top, work.bottom - room); break;
        }
        cols = std::max(1, int((float(work.right - work.left) / scale - 2 * kMargin + kWidgetGap) / kStep));
        rows = std::max(1, int((float(work.bottom - work.top) / scale - 2 * kMargin + kWidgetGap) / kStep));
    }

    // Each half hugs its own edge. Leave the unused width in the middle.
    RECT CellRect(int col, int row, WidgetSize size) const
    {
        const int visual = onRight ? cols - col - WidgetCols(size) : col;
        const bool right = 2 * visual + WidgetCols(size) >= cols;
        const float left = right ? float(work.right - work.left) / scale - kMargin - float(cols - visual - WidgetCols(size)) * kStep - WidgetWidth(size) :
                                   kMargin + float(visual) * kStep;
        const LONG x = work.left + std::lround(left * scale), y = work.top + std::lround((kMargin + float(row) * kStep) * scale);
        return {x, y, x + std::lround(WidgetWidth(size) * scale), y + std::lround(WidgetHeight(size) * scale)};
    }

    D2D1_POINT_2F DropCell(RECT cur, WidgetSize size) const
    {
        float col = (float(cur.left - work.left) / scale - kMargin) / kStep;
        if (cur.left + cur.right > work.left + work.right)
            col = float(cols - WidgetCols(size)) - (float(work.right - cur.right) / scale - kMargin) / kStep;
        if (onRight)
            col = float(cols - WidgetCols(size)) - col;
        return {col, (float(cur.top - work.top) / scale - kMargin) / kStep};
    }
};

class DesktopWidgets {
public:
    explicit DesktopWidgets(HINSTANCE instance);
    ~DesktopWidgets();
    DesktopWidgets(const DesktopWidgets&) = delete;
    DesktopWidgets& operator=(const DesktopWidgets&) = delete;

    void SetEnabled(bool on);
    void PrepareForExit();
    void SetStatus(const SystemStatus& status);
    void SetOnRight(bool onRight)
    {
        if (std::exchange(onRight_, onRight) != onRight)
            PlaceAll(true);
    }
    void SetBarEdge(BarEdge edge)
    {
        if (std::exchange(barEdge_, edge) != edge)
            PlaceAll(true);
    }
    // The bar's monitor: the widgets live in its work area, where its capture gives them glass.
    void SetMonitor(HMONITOR monitor, bool refresh = false)
    {
        if (std::exchange(monitor_, monitor) != monitor || refresh)
            PlaceAll(false);
    }
    void SetMaterial(WidgetMaterial material);
    // A language change: the weather's labels are fetched, so fetch them again and repaint.
    void ReloadLanguage();
    WidgetAddResult Add(WidgetKind kind, WidgetSize size);
    void OnShellRestart();
    static bool ParseNames(const std::wstring& kind, const std::wstring& size, WidgetKind& outKind, WidgetSize& outSize);

    std::function<void()> onCalendar;    // a calendar widget was clicked
    std::function<void()> onAddWidgets;  // "添加小组件…": the settings app's widget gallery
    std::function<void()> onStatusRequest;
    GlassMenu* menu = nullptr;           // a widget's menu (main's)

private:
    static constexpr UINT kSaveFailed = WM_APP + 7;
    static constexpr UINT_PTR kSaveTimer = 6;
    static constexpr UINT kSaveMs = 800;
    struct Widget : WidgetPlacement {
        int downCol = 0;
        std::unique_ptr<Surface> surface;
        bool down = false, dragging = false;
        bool hover = false, tracking = false;
        bool resizing = false, growLeft = false;
        WidgetSize downSize = WidgetSize::Small;
        POINT downAt{};
        RECT downRect{}, glideFrom{}, glideTo{};
        double glideMs = 0;
        std::vector<WidgetHit> hits;
        ULONGLONG photoAt = 0;
        unsigned photoGen = 0;
    };
    static void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);
    static LRESULT CALLBACK HostProc(HWND, UINT, WPARAM, LPARAM);
    void OnTimer(UINT_PTR timer);
    void Build(const WidgetGrid& grid);
    void UpdateSources();
    void OnSourceReady(WidgetKind kind);
    void Clear();
    bool Load();
    void ReportInvalidLayout();
    std::wstring Serialize(const WidgetPlacement* addition = nullptr) const;
    void Save();
    void RetrySave();
    void ReportSaveFailure();
    void PromptRetry(bool exiting);
    void SaveSoon(); // while typing
    void Create(WidgetPlacement item) { widgets_.push_back(std::make_unique<Widget>(Widget{std::move(item)})); }
    bool Has(const Widget* w) const
    {
        return std::ranges::any_of(widgets_, [&](const auto& p) { return p.get() == w; });
    }
    void Remove(Widget& w);
    void RemoveNow(Widget& w);
    void Resize(Widget& w, WidgetSize size);
    // The grid in the work area of the bar's monitor.
    WidgetGrid Grid() const;
    bool Fits(const WidgetGrid& grid, int col, int row, WidgetSize size, const Widget* except) const;
    bool FreeCellNear(const WidgetGrid& grid, float col, float row, WidgetSize size, const Widget* except, int& outCol, int& outRow) const;
    void Place(Widget& w, bool glide, const WidgetGrid& grid);
    void PlaceAll(bool glide);
    void Glide();
    void RequestRestack();
    void Restack();
    void OnDisplayChanged();
    void LogRestackAnomaly(const WidgetStackPlan& plan, HWND fg, DWORD swpErr);
    void Tick();
    void BlinkCaret();
    bool IsOurs(HWND h) const
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        return pid == GetCurrentProcessId();
    }
    // Bottom corner grips: -1 on the left, 1 on the right, 0 outside either grip.
    int GripAt(const Widget& w, POINT screen) const;
    void DragSize(Widget& w, POINT screen);
    LRESULT MouseActivate(const Widget& w, LPARAM lp) const;
    bool UpdateCursor(const Widget& w, LPARAM lp, LRESULT& r) const;
    bool Message(Widget& w, UINT m, WPARAM wp, LPARAM lp, LRESULT& r);
    void Menu(Widget& w);
    void Activate(Widget& w);
    void Paint(Widget& w, Canvas& c);
    static void PaintShadow(Canvas& c, D2D1_RECT_F face);
    // Notes and reminders: a click starts typing, keys edit, losing the focus ends it.
    void Click(Widget& w, POINT content);
    void StartEdit(Widget& w, int item);
    void EndEdit(Widget& w);
    bool Key(Widget& w, UINT m, WPARAM wp);
    void Insert(Widget& w, const std::wstring& s);
    void PlaceImeWindow(Widget& w);
    // Photos: a picture from the folder, read and scaled on a worker thread.
    void PickFolder(Widget& w);
    void PickCity(Widget& w, POINT at);
    void LoadPhoto(Widget& w, bool another);
    void PhotoWorker();
    void SampleSystem();

    struct PhotoJob {
        std::wstring current;
        bool another = false;
        std::wstring folder;
        void* widget = nullptr;
        unsigned gen = 0;
        UINT pw = 0, ph = 0;
        HWND host = nullptr;
    };

    HINSTANCE instance_;
    HWND host_ = nullptr; // timers, the menu's owner
    HWINEVENTHOOK hook_ = nullptr, minHook_ = nullptr, showHook_ = nullptr, uncloakHook_ = nullptr;
    bool enabled_ = false;
    bool layoutLoaded_ = false;
    WidgetLayoutStore layout_;
    bool saveScheduled_ = false, saveNotice_ = false, prompting_ = false, exiting_ = false;
    bool onRight_ = false;
    BarEdge barEdge_ = BarEdge::Bottom;
    HMONITOR monitor_ = nullptr;
    std::vector<std::unique_ptr<Widget>> widgets_;
    // Saved widgets this screen has no room for: kept in the layout
    // file, with their notes, until a larger screen shows them again.
    std::vector<WidgetPlacement> unplaced_;
    WidgetWorld world_;
    WidgetMaterial material_ = WidgetMaterial::Glass;
    std::unique_ptr<WeatherSource> weather_;
    std::unique_ptr<BluetoothBatteries> bluetooth_;
    std::unique_ptr<NetworkMonitor> network_;
    ChineseCalendar lunar_;
    SYSTEMTIME lastTick_{};
    bool watchSystem_ = false, watchNetwork_ = false, watchBattery_ = false;
    uint64_t cpuIdle_ = 0, cpuTotal_ = 0; // the last GetSystemTimes
    unsigned photoGen_ = 0;
    std::mutex photoMu_;
    std::condition_variable photoCv_;
    std::deque<PhotoJob> photoJobs_;
    bool photoStop_ = false;
    std::thread photoWorker_;
    bool restackPosted_ = false;
    bool wasShowDesktop_ = false;
    ULONGLONG lastRestackLog_ = 0;
    std::wstring lastRestackSig_;
    // Only Restack may change a widget's place in the z-order: anything else
    // (showing the window, a click, the system) is held back in WM_WINDOWPOSCHANGING.
    bool zMoving_ = false;
};

} // namespace atrium
