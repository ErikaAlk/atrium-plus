#include "bar_edge.h"
#include "bar_stacking.h"
#include "settings.h"
#include "ui/desktop_widgets.h"

#include <winrt/base.h>

#include <iostream>
#include <stdexcept>

using namespace atrium;

namespace {
const RECT kScreen{-1920, 0, 0, 1080}; // a display left of the primary one

void Require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

bool Same(const RECT& a, const RECT& b) { return EqualRect(&a, &b) != FALSE; }

// A 400 x 64 bar centred along the edge, its outer side on the edge.
RECT Strip(const EdgeFrame& f) { return f.ToArea(RECT{LONG(f.Along() / 2) - 200, LONG(f.Across()) - 64, LONG(f.Along() / 2) + 200, LONG(f.Across())}); }

void CheckPlacement()
{
    Require(Same(Strip({BarEdge::Bottom, kScreen}), {-1160, 1016, -760, 1080}), "bottom: the strip sits on the bottom edge");
    Require(Same(Strip({BarEdge::Top, kScreen}), {-1160, 0, -760, 64}), "top: the strip sits on the top edge");
    Require(Same(Strip({BarEdge::Left, kScreen}), {-1920, 340, -1856, 740}), "left: the strip runs down the left edge");
    Require(Same(Strip({BarEdge::Right, kScreen}), {-64, 340, 0, 740}), "right: the strip runs down the right edge");
}

void CheckWidgetGrid()
{
    const WidgetGrid desktop{kScreen, 1.f, BarEdge::Bottom, false};
    Require(desktop.cols == 10 && desktop.rows == 5, "desktop grid reserves the bar and both margins");
    Require(Same(desktop.CellRect(0, 0, WidgetSize::Small), {-1896, 24, -1732, 188}), "leftmost widget starts at the margin");
    Require(Same(desktop.CellRect(8, 3, WidgetSize::Large), {-368, 564, -24, 908}), "rightmost widget ends at the margin");
    for (BarEdge edge : {BarEdge::Bottom, BarEdge::Top, BarEdge::Left, BarEdge::Right})
        for (float scale : {1.f, 1.25f, 1.5f, 1.75f, 2.f})
            for (bool right : {false, true}) {
                const WidgetGrid grid{kScreen, scale, edge, right};
                for (WidgetSize size : {WidgetSize::Small, WidgetSize::Medium, WidgetSize::Large})
                    for (int row = 0; row <= grid.rows - WidgetRows(size); ++row)
                        for (int col = 0; col <= grid.cols - WidgetCols(size); ++col) {
                            const auto cell = grid.DropCell(grid.CellRect(col, row, size), size);
                            Require(std::lround(cell.x) == col && std::lround(cell.y) == row, "a drop on the same cell preserves its location");
                        }
            }
}

void CheckWidgetRetry(const std::wstring& path)
{
    const std::wstring original = ReadTextFile(path);
    const std::wstring edited = LR"({"widgets":[{"kind":"notes","text":"失焦后的便签"}]})";
    const std::wstring latest = LR"({"widgets":[{"kind":"notes","text":"再次修改"}]})";
    const std::wstring added = LR"({"widgets":[{"kind":"notes","text":"再次修改"},{"kind":"battery"}]})";
    WidgetLayoutStore restored(path);
    Require(GetFileAttributesW(restored.DraftPath().c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND, "draft already exists");
    {
        WidgetLayoutStore first(path);
        Require(first.Load().has_value(), "load before taking the read lock");
        winrt::file_handle hold(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        Require(hold && !WriteTextFile(path, edited), "a read lock rejects atomic replacement");
        Require(!first.SaveAddition(added) && !first.Pending(), "a rejected addition cannot appear later");
        Require(!first.Save(edited) && first.Pending() && first.Durable(), "keep failed edits on disk");
        Require(!first.Save(latest) && !first.SaveAddition(added), "editing a draft retains the latest note without the failed addition");
        Require(ReadTextFile(path) == original, "a failed replacement leaves the previous layout on disk");
        auto reopened = restored.Load();
        Require(reopened && reopened->size() == 1 && reopened->front().content.text == L"再次修改", "restore the latest note after reopening");
        Require(!restored.Retry() && restored.Durable(), "recovery still respects the lock");
    }
    Require(restored.Retry() && !restored.Pending() && ReadTextFile(path) == latest, "retry after unlocking");
    Require(GetFileAttributesW(restored.DraftPath().c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND, "draft was retired");
    Require(restored.SaveAddition(added) && ReadTextFile(path) == added, "only successful additions reach disk");
}

void CheckWidgetConflicts(const std::wstring& path)
{
    WidgetLayoutStore store(path);
    Require(store.Load().has_value(), "load before external changes");
    const std::wstring original = ReadTextFile(path);
    const std::wstring edited = LR"({"widgets":[{"kind":"notes","text":"未保存"}]})";
    const std::wstring external = LR"({"widgets":[{"kind":"notes","text":"外部修改"}]})";
    Require(WriteTextFile(path, external) && !store.Save(edited) && store.Durable(), "an external change prevents replacement");
    Require(!WidgetLayoutStore(path).Load() && !store.Retry() && ReadTextFile(path) == external, "reopening cannot overwrite newer data");
    Require(WriteTextFile(path, original) && store.Retry() && ReadTextFile(path) == edited, "resolve the conflict and retry");
    Require(WriteTextFile(store.DraftPath(), external), "create a file outside the draft format");
    Require(!WidgetLayoutStore(path).Load() && !store.Save(original) && !store.Durable(), "an unrelated draft name must be protected");
    Require(ReadTextFile(store.DraftPath()) == external && ReadTextFile(path) == edited, "both files are untouched");
    auto memory = store.Load();
    Require(memory && memory->size() == 2, "turning widgets off and on retains edits even when a draft cannot be written");
    Require(DeleteFileW(store.DraftPath().c_str()) && store.Retry() && ReadTextFile(path) == original, "retry from memory after resolving the conflict");
    {
        constexpr DWORD kShare = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        winrt::file_handle writer(CreateFileW(path.c_str(), GENERIC_WRITE, kShare, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        Require(writer && !store.Save(edited) && store.Durable(), "do not replace a file held by another writer");
        Require(WriteTextFile(store.DraftPath(), external) && !store.Retry() && !store.Durable(), "do not retire another writer's draft");
        Require(ReadTextFile(store.DraftPath()) == external && ReadTextFile(path) == original, "external edits stay intact");
    }
    Require(DeleteFileW(store.DraftPath().c_str()) && store.Retry() && ReadTextFile(path) == edited, "recreate a missing draft during retry");
}

void CheckWidgetFiles()
{
    const std::wstring path = L"bar_edge_widgets_" + std::to_wstring(GetCurrentProcessId()) + L".json";
    Require(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND, "test file already exists");
    const auto defaults = ReadWidgetLayout(path);
    Require(defaults && defaults->size() == 4, "a missing file creates the initial layout");
    Require(WriteTextFile(path, LR"({"widgets":[]})"), "could not write empty list");
    const auto empty = ReadWidgetLayout(path);
    Require(empty && empty->empty(), "an empty list stays empty");
    const std::wstring invalid[] = {
        L"",
        L"{",
        L"{}",
        LR"({"widgets":{}})",
        LR"({"widgets":[null]})",
        LR"({"widgets":[{"kind":"notes","text":"保留"},{"kind":"unknown"}]})",
        LR"({"widgets":[{"kind":"notes","col":2147483648}]})",
        LR"({"widgets":[{"kind":"notes","row":1e100}]})",
        LR"({"widgets":[{"kind":"notes","row":1.5}]})",
        LR"({"widgets":[{"kind":"notes","col":-1}]})",
        LR"({"widgets":[{"kind":"battery","size":"large"}]})",
        LR"({"widgets":[{"kind":"clock","cities":[3]}]})",
        LR"({"widgets":[{"kind":"notes","text":42}]})",
        LR"({"widgets":[{"kind":"reminders","items":[{"text":"保留"},null]}]})",
        LR"({"widgets":[{"kind":"reminders","items":[{"text":"保留","done":1}]}]})",
        LR"({"widgets":[{"kind":"notes","text":")" + std::wstring(8193, L'字') + LR"("}]})",
        LR"({"widgets":[{"kind":"reminders","items":[{"text":")" + std::wstring(513, L'字') + LR"("}]}]})",
    };
    for (const auto& text : invalid) {
        Require(WriteTextFile(path, text), "could not write the widget input");
        WidgetLayoutStore store(path);
        Require(!store.Load() && !store.SaveAddition(LR"({"widgets":[{"kind":"clock"}]})") && ReadTextFile(path) == text, "protect malformed layouts");
    }
    Require(WriteTextFile(path, LR"({"widgets":[{"kind":"notes","text":"便签","col":2147483647},{"kind":"reminders","items":[{"text":"提醒","done":true}]}]})"),
            "could not write the valid layout");
    {
        winrt::file_handle hold(CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        Require(hold && !ReadWidgetLayout(path), "an unreadable file must not become a first run");
    }
    const auto saved = ReadWidgetLayout(path);
    if (!saved || saved->size() != 2)
        throw std::runtime_error("expected the saved note and reminders");
    Require(saved->front().col == INT_MAX && saved->front().content.text == L"便签", "preserve out-of-view notes");
    const auto& items = saved->back().content.items;
    Require(items.size() == 1 && items.front().text == L"提醒" && items.front().done, "preserve reminder text and state");
    CheckWidgetRetry(path);
    CheckWidgetConflicts(path);
    Require(DeleteFileW(path.c_str()) != FALSE, "could not remove the widget test input");
}

void CheckRoundTrip()
{
    for (BarEdge edge : {BarEdge::Bottom, BarEdge::Top, BarEdge::Left, BarEdge::Right}) {
        const EdgeFrame f{edge, kScreen};
        const POINT p{-700, 333};
        const POINT back = f.ToArea(f.FromArea(p));
        Require(back.x == p.x && back.y == p.y, "a point comes back to where it was");
        const RECT r{-1500, 100, -1400, 180};
        Require(Same(f.ToArea(f.FromArea(r)), r), "a rect comes back to where it was");
    }
}

void CheckAxes()
{
    // u grows left to right on horizontal edges and top to bottom on vertical ones; v grows toward the edge.
    const EdgeFrame left{BarEdge::Left, kScreen}, top{BarEdge::Top, kScreen};
    Require(left.Along() == 1080 && left.Across() == 1920, "a side edge runs along the screen's height");
    Require(left.FromArea(POINT{-1920, 10}).x == 10 && left.FromArea(POINT{-1920, 10}).y == 1920, "left: the edge is the far end of v");
    Require(top.FromArea(POINT{-1910, 0}).y == 1080, "top: the edge is the far end of v");
    Require(ParseBarEdge(L"right") == BarEdge::Right && ParseBarEdge(L"") == BarEdge::Bottom, "setting names map to edges");
}

void CheckEdgeOf()
{
    // The primary display, whatever its size: each strip is told by its shape and side.
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    for (BarEdge edge : {BarEdge::Bottom, BarEdge::Top, BarEdge::Left, BarEdge::Right})
        Require(EdgeOf(Strip({edge, mi.rcMonitor})) == edge, "a strip's edge is read back from its rect");
}

RECT GlassBand(BarEdge edge, const RECT& win, int winW, int insetTop, int barH)
{
    return EdgeFrame{edge, win}.ToArea(RECT{0, insetTop, winW, insetTop + barH});
}

RECT ShortenEdge(RECT r, BarEdge edge, int by)
{
    switch (edge) {
    case BarEdge::Bottom: r.bottom -= by; break;
    case BarEdge::Top: r.top += by; break;
    case BarEdge::Left: r.left += by; break;
    case BarEdge::Right: r.right -= by; break;
    }
    return r;
}

LONG OuterEdge(const RECT& r, BarEdge edge)
{
    switch (edge) {
    case BarEdge::Bottom: return r.bottom;
    case BarEdge::Top: return r.top;
    case BarEdge::Left: return r.left;
    case BarEdge::Right: return r.right;
    }
    return 0;
}

void CheckBarWindowPlacement()
{
    const int winW = 600, barH = 60, insetTop = 18, inset = 14, winH = barH + insetTop + inset;

    // #141: secondary display at positive or negative coordinates, hidden taskbar, stale work-area deduction.
    for (const RECT& mon : {RECT{1920, 0, 3840, 1080}, RECT{-1920, -200, 0, 880}}) {
        for (int shortBy : {48, 60, 72, barH}) {
            RECT work = ShortenEdge(mon, BarEdge::Bottom, shortBy);
            work.left += 80; // other axis keeps using work area
            const RECT win = PlaceBarWindow({BarEdge::Bottom, mon, work, winW, winH, barH, 0, insetTop, true, 0});
            const RECT glass = GlassBand(BarEdge::Bottom, win, winW, insetTop, barH);
            Require(glass.bottom == mon.bottom, "#141: hidden taskbar anchors glass to monitor bottom");
            Require((win.left + win.right) == (work.left + work.right), "other axis stays centred in work area");
        }
    }

    // Coexisting with a visible system taskbar: work area + own reserve, clamped to monitor.
    const RECT primary{0, 0, 1920, 1080};
    {
        const RECT work{0, 0, 1920, 1080 - 48 - barH};
        const RECT win = PlaceBarWindow({BarEdge::Bottom, primary, work, winW, winH, barH, 0, insetTop, false, barH});
        const RECT glass = GlassBand(BarEdge::Bottom, win, winW, insetTop, barH);
        Require(glass.bottom == 1080 - 48, "coexisting: glass sits above the 48 px system taskbar");
    }
    for (BarEdge edge : {BarEdge::Bottom, BarEdge::Top, BarEdge::Left, BarEdge::Right}) {
        const RECT win = PlaceBarWindow({edge, primary, primary, winW, winH, barH, 0, insetTop, false, barH});
        const RECT glass = GlassBand(edge, win, winW, insetTop, barH);
        Require(OuterEdge(glass, edge) == OuterEdge(primary, edge), "coexisting: own reserve is clamped inside monitor");
    }

    // All four edges with hidden taskbar and margin 0 and 10.
    for (int margin : {0, 10}) {
        for (BarEdge edge : {BarEdge::Bottom, BarEdge::Top, BarEdge::Left, BarEdge::Right}) {
            const RECT work = ShortenEdge(kScreen, edge, 48);
            const RECT win = PlaceBarWindow({edge, kScreen, work, winW, winH, barH, margin, insetTop, true, 0});
            const RECT glass = GlassBand(edge, win, winW, insetTop, barH);
            const LONG sign = (edge == BarEdge::Top || edge == BarEdge::Left) ? 1 : -1;
            Require(OuterEdge(glass, edge) == OuterEdge(kScreen, edge) + sign * margin, "four edges: glass sits margin px from monitor edge");
        }
    }
}

void CheckTopmostCoverPolicy()
{
    Require(ShouldIgnoreTopmostCover(L"#32768", 0, 0, false, false), "native menu class is ignored");
    Require(ShouldIgnoreTopmostCover(L"tooltips_class32", 0, 0, false, false), "tooltip class is ignored");
    Require(ShouldIgnoreTopmostCover(L"CustomOverlay", 0, WS_EX_TRANSPARENT | WS_EX_LAYERED, false, false), "click-through overlay is ignored");

    // Foreign menu-shaped popups (including single-bit border/dlgframe, since WS_CAPTION is two bits).
    Require(ShouldIgnoreTopmostCover(L"Qt5QWindowPopupDropShadowSaveBits", WS_POPUP | WS_BORDER, WS_EX_TOOLWINDOW, false, false),
            "toolwindow popup with 1px border is ignored");
    Require(ShouldIgnoreTopmostCover(L"WpsSyncPopup", WS_POPUP | WS_DLGFRAME, WS_EX_NOACTIVATE, false, false), "noactivate popup with dlgframe is ignored");
    Require(ShouldIgnoreTopmostCover(L"Chrome_WidgetWin_1", WS_POPUP, 0, true, false), "foreground popup menu is ignored");
    Require(ShouldIgnoreTopmostCover(L"CustomTrayMenu", WS_POPUP, 0, false, true), "popup whose owner is foreground is ignored");

    // Non-menu windows must not be ignored.
    Require(!ShouldIgnoreTopmostCover(L"CustomPopup", WS_POPUP, 0, false, false), "background popup without tool/noactivate is not ignored");
    Require(!ShouldIgnoreTopmostCover(L"CustomDialog", WS_POPUP | WS_CAPTION, WS_EX_TOOLWINDOW, true, true), "popup with full WS_CAPTION is not ignored");
    Require(!ShouldIgnoreTopmostCover(L"CustomApp", WS_POPUP, WS_EX_APPWINDOW | WS_EX_TOOLWINDOW, true, true), "WS_EX_APPWINDOW is not ignored");
    Require(!ShouldIgnoreTopmostCover(L"OverlappedApp", WS_OVERLAPPEDWINDOW, WS_EX_TOOLWINDOW, true, true), "non-popup window is not ignored");
}
} // namespace

int main()
{
    try {
        CheckPlacement();
        CheckWidgetGrid();
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        CheckWidgetFiles();
        winrt::uninit_apartment();
        CheckRoundTrip();
        CheckAxes();
        CheckEdgeOf();
        CheckBarWindowPlacement();
        CheckTopmostCoverPolicy();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    std::cout << "bar edge: all checks passed\n";
    return 0;
}
