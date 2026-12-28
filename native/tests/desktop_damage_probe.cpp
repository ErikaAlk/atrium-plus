#include "log.h"
#include "render/capture.h"
#include "render/glass_renderer.h"

#include <algorithm>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

// 直接比较同一台显示器上连续两帧的像素。只输出计数，不保存桌面图像。
struct Region {
    RECT area;
    winrt::com_ptr<ID3D11Texture2D> staging;
    std::vector<unsigned char> previous;
    unsigned skipped = 0;
    unsigned changes = 0;

    void Init(const atrium::Gpu& gpu)
    {
        const UINT width = area.right - area.left, height = area.bottom - area.top;
        D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
        winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, staging.put()));
        previous.resize(size_t(width) * height * 4);
    }

    bool Check(const atrium::Gpu& gpu, atrium::BackdropSource& capture, ID3D11Texture2D* frame, bool first)
    {
        const bool reuse = capture.Unchanged(area);
        D3D11_BOX box{UINT(area.left), UINT(area.top), 0, UINT(area.right), UINT(area.bottom), 1};
        auto* ctx = gpu.context.get();
        ctx->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, frame, 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        winrt::check_hresult(ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
        const size_t rowSize = size_t(box.right - box.left) * 4;
        bool changed = false;
        for (size_t y = 0; y < box.bottom - box.top; ++y) {
            const auto* row = static_cast<const unsigned char*>(mapped.pData) + y * mapped.RowPitch;
            auto* data = previous.data() + y * rowSize;
            changed |= std::memcmp(data, row, rowSize) != 0;
            std::memcpy(data, row, rowSize);
        }
        ctx->Unmap(staging.get(), 0);
        skipped += reuse;
        changes += !first && changed;
        return !reuse || (!first && !changed);
    }
};

RECT BarArea(RECT bounds)
{
    RECT window{}, area{};
    if (GetWindowRect(FindWindowW(L"AtriumBarVisual", nullptr), &window)) {
        InflateRect(&window, atrium::GlassRenderer::kPad, atrium::GlassRenderer::kPad);
        if (IntersectRect(&area, &window, &bounds)) {
            OffsetRect(&area, -bounds.left, -bounds.top);
            return area;
        }
    }
    const LONG height = bounds.bottom - bounds.top;
    return {0, std::max(0L, height - 192), bounds.right - bounds.left, height};
}

ID3D11Texture2D* NextFrame(atrium::DuplicationCapture& capture)
{
    const auto deadline = GetTickCount64() + 5000;
    while (!capture.Lost()) {
        const auto now = GetTickCount64();
        if (now >= deadline)
            return nullptr;
        if (auto* frame = capture.AcquireFor(static_cast<UINT>(deadline - now)))
            return frame;
    }
    return nullptr;
}

bool Run()
{
    HMONITOR monitor = MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info{sizeof(info)};
    winrt::check_bool(GetMonitorInfoW(monitor, &info));
    const auto gpu = atrium::Gpu::ForMonitor(monitor);
    HRESULT hr = S_OK;
    bool elsewhere = false;
    auto capture = atrium::DuplicationCapture::Create(gpu, monitor, hr, elsewhere);
    if (!capture) {
        std::cerr << "DXGI 复制桌面失败，错误代码 " << std::hex << hr << '\n';
        return false;
    }
    Region bar{BarArea(info.rcMonitor)}, corner{{0, 0, 96, 96}};
    bar.Init(gpu);
    corner.Init(gpu);
    constexpr int kFrames = 240;
    for (int i = 0; i < kFrames; ++i) {
        if (i == kFrames / 2) {
            capture->SetPaused(true);
            capture->SetPaused(false);
            // 暂停会释放桌面复制对象，恢复后与渲染主循环一样重新创建。
            if (capture->Lost()) {
                capture = atrium::DuplicationCapture::Create(gpu, monitor, hr, elsewhere);
                if (!capture) {
                    std::cerr << "恢复桌面复制失败，错误代码 " << std::hex << hr << '\n';
                    return false;
                }
            }
        }
        auto* frame = NextFrame(*capture);
        if (!frame) {
            std::cerr << "等待桌面变化超时或显示器状态改变。\n";
            return false;
        }
        const bool first = i == 0 || i == kFrames / 2;
        if (!bar.Check(gpu, *capture, frame, first) || !corner.Check(gpu, *capture, frame, first)) {
            std::cerr << "画面或变化范围校验失败，序号 " << i + 1 << '\n';
            return false;
        }
        capture->Release();
    }
    std::cout << "采集 " << kFrames << " 帧，任务栏 " << bar.area.right - bar.area.left << "×" << bar.area.bottom - bar.area.top << "，省略 " << bar.skipped
              << " 帧，变化 " << bar.changes << " 帧。左上角省略 " << corner.skipped << " 帧，变化 " << corner.changes << " 帧。\n";
    if (!bar.skipped && !corner.skipped) {
        std::cerr << "系统没有提供可复用的画面区域，未验证省略处理的分支。\n";
        return false;
    }
    return true;
}

} // namespace

int main()
{
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const bool ok = Run();
    atrium::ShutdownLog();
    return ok ? 0 : 1;
}
