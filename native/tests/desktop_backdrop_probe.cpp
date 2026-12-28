#include "log.h"
#include "render/desktop_backdrop.h"

#include <iostream>

namespace {

bool ReadPicture(atrium::DesktopBackdrop& backdrop, HANDLE frame, const std::wstring& mode)
{
    const auto version = backdrop.Version();
    const auto deadline = GetTickCount64() + 8000;
    const bool desktop = mode == L"desktop";
    for (;;) {
        backdrop.Update(mode);
        if (backdrop.Version() != version && backdrop.HasDesktopFrame() == desktop)
            break;
        if (GetTickCount64() >= deadline || WaitForSingleObject(frame, 100) == WAIT_FAILED)
            return false;
    }
    if (!backdrop.Texture())
        return false;
    D3D11_TEXTURE2D_DESC desc{};
    backdrop.Texture()->GetDesc(&desc);
    const auto origin = backdrop.Origin();
    const RECT area{origin.x, origin.y, origin.x + LONG(desc.Width), origin.y + LONG(desc.Height)};
    return !IsRectEmpty(&area) && backdrop.ChangedSince(version, area) && !backdrop.ChangedSince(backdrop.Version(), area);
}

bool Cycle(atrium::DesktopBackdrop& backdrop, HANDLE frame)
{
    // 取消尚在后台启动的捕获，再读一次完整桌面。旧回调不能影响新的会话。
    backdrop.Update(L"desktop");
    backdrop.Update(L"off");
    if (backdrop.Texture() || !ReadPicture(backdrop, frame, L"desktop"))
        return false;
    backdrop.Update(L"off");
    return !backdrop.Texture();
}

bool Run()
{
    winrt::handle frame{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    if (!frame)
        return false;
    const auto gpu = atrium::Gpu::ForMonitor(MonitorFromPoint(POINT{}, MONITOR_DEFAULTTOPRIMARY));
    atrium::DesktopBackdrop backdrop(gpu, frame.get());
    if (!ReadPicture(backdrop, frame.get(), L"wallpaper") || !ReadPicture(backdrop, frame.get(), L"desktop"))
        return false;
    backdrop.Update(L"off");
    if (!Cycle(backdrop, frame.get()) || !Cycle(backdrop, frame.get()))
        return false;
    DWORD before = 0, after = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &before))
        return false;
    constexpr int kCycles = 16;
    for (int i = 0; i < kCycles; ++i) {
        if (!Cycle(backdrop, frame.get()))
            return false;
    }
    if (!GetProcessHandleCount(GetCurrentProcess(), &after))
        return false;
    std::cout << "桌面捕获启动和取消 " << kCycles << " 轮，进程句柄 " << before << " → " << after << '\n';
    return after < before + kCycles;
}

} // namespace

int main()
{
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const bool ok = Run();
    atrium::ShutdownLog();
    if (!ok)
        std::cerr << "无法读到桌面或壁纸，或切换捕获后资源持续增加。\n";
    return ok ? 0 : 1;
}
