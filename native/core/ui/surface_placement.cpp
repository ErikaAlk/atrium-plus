// 弹窗和桌面小组件的位置、输入区域及调整尺寸时的缓冲区预留。
#include "ui/surface.h"

#include <cmath>

namespace atrium {

void Surface::Place(RECT rect, HWND behind)
{
    rect_ = rect;
    scale_ = PopupScale(rect);
    int inset = InsetPx();
    window_ = RECT{rect.left - inset, rect.top - inset, rect.right + inset, rect.bottom + inset};
    ApplyPlacement(behind);
}

void Surface::ApplyPlacement(HWND behind)
{
    if (desktopLayer_) {
        MONITORINFO monitor{sizeof(monitor)};
        GetMonitorInfoW(MonitorFromRect(&rect_, MONITOR_DEFAULTTONEAREST), &monitor);
        if (!EqualRect(&nativeWindow_, &monitor.rcMonitor)) {
            nativeWindow_ = monitor.rcMonitor;
            SetWindowPos(hwnd_, nullptr, nativeWindow_.left, nativeWindow_.top, nativeWindow_.right - nativeWindow_.left,
                         nativeWindow_.bottom - nativeWindow_.top, SWP_NOACTIVATE | SWP_NOZORDER);
            inputRegion_ = {};
        }
        // The host has no full-screen bitmap. Its region admits only the
        // widget and shadow; include the previous frame while it is in flight.
        RECT region = window_;
        if (!IsRectEmpty(&presentedWindow_))
            UnionRect(&region, &region, &presentedWindow_);
        OffsetRect(&region, -nativeWindow_.left, -nativeWindow_.top);
        if (!EqualRect(&region, &inputRegion_)) {
            HRGN shape = CreateRectRgn(region.left, region.top, region.right, region.bottom);
            if (SetWindowRgn(hwnd_, shape, FALSE))
                inputRegion_ = region; // Windows owns the region after success
            else
                DeleteObject(shape);
        }
        return;
    }
    SetWindowPos(hwnd_, behind ? behind : HWND_TOPMOST, window_.left, window_.top, window_.right - window_.left, window_.bottom - window_.top, SWP_NOACTIVATE);
    ApplyRegion();
}

void Surface::SetRegion(D2D1_RECT_F dip)
{
    region_ = dip;
    regionNone_ = false;
    ApplyRegion();
}

void Surface::SetRegionNone()
{
    regionNone_ = true;
    ApplyRegion();
}

void Surface::ApplyRegion()
{
    if (desktopLayer_)
        return; // its own region (ApplyPlacement)
    RECT r{};
    if (regionNone_) {
        r = RECT{-1, -1, -1, -1}; // apart from the whole window's empty rectangle
    } else if (region_.right > region_.left && region_.bottom > region_.top) {
        const int inset = InsetPx();
        r = RECT{LONG(std::floor(region_.left * scale_)), LONG(std::floor(region_.top * scale_)), LONG(std::ceil(region_.right * scale_)) + 2 * inset,
                 LONG(std::ceil(region_.bottom * scale_)) + 2 * inset};
    }
    if (EqualRect(&r, &inputRegion_))
        return;
    HRGN shape = regionNone_ ? CreateRectRgn(0, 0, 0, 0) : IsRectEmpty(&r) ? nullptr : CreateRectRgn(r.left, r.top, r.right, r.bottom);
    if (SetWindowRgn(hwnd_, shape, FALSE))
        inputRegion_ = r; // Windows owns the region after success
    else if (shape)
        DeleteObject(shape);
}

void Surface::Move(RECT rect)
{
    // Keep each desktop content frame paired with its glass geometry.
    // Input can replace the next request
    // while the current one is in flight, without waiting on the UI thread.
    if (desktopLayer_ && visible_ && glassReady_ && presentPending_) {
        nextResize_ = rect;
        frameWanted_ = true;
        return;
    }
    if (EqualRect(&rect, &rect_))
        return;
    bool resized = rect.right - rect.left != rect_.right - rect_.left || rect.bottom - rect.top != rect_.bottom - rect_.top;
    Place(rect);
    if (visible_) {
        PublishPanel();
        if (resized || desktopLayer_) // desktop translation travels with the pixel buffer
            Invalidate();
    }
}

void Surface::ReserveResize(D2D1_SIZE_F sizeDip)
{
    const bool release = sizeDip.width == 0 && sizeDip.height == 0;
    releaseResize_ = release && (presentPending_ || nextResize_.has_value());
    if (releaseResize_)
        return; // first finish the final geometry frame, then return its spare buffers
    if (resizeReserve_.width == sizeDip.width && resizeReserve_.height == sizeDip.height)
        return;
    resizeReserve_ = sizeDip;
    presentPending_ = false;
    if (visible_) {
        PublishPanel();
        Invalidate();
    }
}

} // namespace atrium
