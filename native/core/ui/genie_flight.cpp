// 最小化动画的首帧准备、图层位置和窗口裁剪。
#include "ui/genie_minimize.h"

#include <dwmapi.h>

#include <algorithm>
#include <cwchar>
#include <iterator>
#include <string>
#include <utility>

namespace atrium {

RECT GenieMinimize::Frame(HWND h)
{
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))))
        GetWindowRect(h, &r);
    return r;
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

void GenieMinimize::HandleMouseInput(HRAWINPUT handle)
{
    RAWINPUT input{};
    UINT size = sizeof(input);
    if (GetRawInputData(handle, RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) != sizeof(input) || input.header.dwType != RIM_TYPEMOUSE)
        return;
    const USHORT buttons = input.data.mouse.usButtonFlags;
    if (buttons & RI_MOUSE_LEFT_BUTTON_DOWN) {
        POINT pt{};
        GetCursorPos(&pt);
        const RECT r = Frame(held_);
        const int edge = MulDiv(200, GetDpiForWindow(held_), 96);
        if (GetForegroundWindow() == held_ && PtInRect(&r, pt) && pt.y - r.top < edge / 3 && (pt.x - r.left < edge || r.right - pt.x < edge))
            Prepare(held_);
    }
    if ((buttons & RI_MOUSE_LEFT_BUTTON_UP) && prepared_)
        SetTimer(surface_.Hwnd(), kButtonTimer, 100, nullptr);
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

void GenieMinimize::PresentBeforeMinimize(HWND window)
{
    Prepare(window);
    if (!prepared_ || prepared_->window != window)
        return;
    KillTimer(surface_.Hwnd(), kButtonTimer);
    const RECT frame = prepared_->from;
    wchar_t name[64]{};
    GetClassNameW(window, name, int(std::size(name)));
    if (!std::wcscmp(name, L"AtriumFinderWindow")) {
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
    surface_.SetRegion(D2D1::RectF((frame.left - origin.left) / scale, (frame.top - origin.top) / scale, (frame.right - origin.left) / scale,
                                   (frame.bottom - origin.top) / scale));
    surface_.Invalidate();
    DwmFlush();
    SetTimer(surface_.Hwnd(), kButtonTimer, 300, nullptr);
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

} // namespace atrium
