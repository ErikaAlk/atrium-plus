#include "log.h"
#include "ui/window_snapshot.h"

#include <dwmapi.h>

#include <chrono>
#include <iostream>

namespace {

constexpr UINT kPicture = WM_APP + 1;

bool CaptureOne(atrium::WindowSnapshots& snapshots, HWND hwnd)
{
    snapshots.Request(hwnd, 64, 64, 0, 1600);
    const auto deadline = GetTickCount64() + 3000;
    for (;;) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.hwnd == hwnd && msg.message == kPicture) {
                const auto results = snapshots.Take();
                if (results.size() != 1 || results.front().window != hwnd)
                    return false;
                const auto& picture = results.front().large;
                if (!picture.ok || picture.width < 10 || picture.height < 10 || picture.image.Empty()) {
                    std::cerr << "窗口图像为空。\n";
                    return false;
                }
                const size_t center = (size_t(picture.image.height / 2) * picture.image.width + picture.image.width / 2) * 4;
                const size_t left = (size_t(picture.image.height / 2) * picture.image.width + picture.image.width / 8) * 4;
                if (picture.image.Bytes().at(left) == picture.image.Bytes().at(center) &&
                    picture.image.Bytes().at(left + 1) == picture.image.Bytes().at(center + 1) &&
                    picture.image.Bytes().at(left + 2) == picture.image.Bytes().at(center + 2)) {
                    std::cerr << "截图中缺少测试色块。\n";
                    return false;
                }
                if (picture.image.Bytes().at(center + 3) != 255) {
                    std::cerr << "图像中心的透明度异常。\n";
                    return false;
                }
                return true;
            }
            DispatchMessageW(&msg);
        }
        const auto now = GetTickCount64();
        if (now >= deadline || MsgWaitForMultipleObjectsEx(0, nullptr, DWORD(deadline - now), QS_ALLINPUT, MWMO_INPUTAVAILABLE) != WAIT_OBJECT_0)
            return false;
    }
}

bool Run(HWND hwnd)
{
    atrium::WindowSnapshots snapshots(hwnd, kPicture, atrium::WindowSnapshots::Source::Compositor);
    for (int i = 0; i < 6; ++i) {
        if (!CaptureOne(snapshots, hwnd)) {
            std::cerr << "无法从测试窗口获取有效图像，请确认当前桌面可以捕获窗口。\n";
            return false;
        }
    }
    DWORD before = 0, after = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &before))
        return false;
    constexpr int kCount = 48;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kCount; ++i) {
        if (!CaptureOne(snapshots, hwnd)) {
            std::cerr << "窗口截图失败，序号 " << i + 1 << '\n';
            return false;
        }
    }
    if (!GetProcessHandleCount(GetCurrentProcess(), &after))
        return false;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    std::cout << "采集 " << kCount << " 次，耗时 " << elapsed.count() << " 毫秒，句柄数量 " << before << " → " << after << '\n';
    // 允许系统线程池调整规模，但不能每次截图都留下一个新的捕获线程。
    return after < before + kCount;
}

} // namespace

int main()
{
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const int x = (GetSystemMetrics(SM_CXSCREEN) - 960) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - 540) / 2;
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP | SS_GRAYRECT, x, y, 960, 540, nullptr, nullptr,
                                GetModuleHandleW(nullptr), nullptr);
    if (!hwnd)
        return 1;
    // 纯色窗口会被捕获器识别为空白帧。检查左侧色块以确认得到的是测试窗口。
    if (!CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_BLACKRECT, 0, 0, 240, 540, hwnd, nullptr, GetModuleHandleW(nullptr), nullptr)) {
        DestroyWindow(hwnd);
        return 1;
    }
    SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    UpdateWindow(hwnd);
    DwmFlush();
    const bool ok = Run(hwnd);
    DestroyWindow(hwnd);
    atrium::ShutdownLog();
    return ok ? 0 : 1;
}
