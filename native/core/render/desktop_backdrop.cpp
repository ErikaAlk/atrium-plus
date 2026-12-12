#include "desktop_backdrop.h"

#include "../log.h"
#include "../clock.h"

#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;

namespace atrium {

namespace {

constexpr double kRetryMs = 2000;   // the desktop window is gone (Explorer restarting)
constexpr DWORD kWallpaperPollMs = 3000;
// 桌面窗口的捕获通常 60 ms 内就绪；超过这么久仍未就绪，才合成壁纸先顶上。
constexpr double kWallpaperFallbackMs = 400;

std::wstring TranscodedWallpaper()
{
    PWSTR roaming = nullptr;
    std::wstring p;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &roaming)))
        p = std::wstring(roaming) + L"\\Microsoft\\Windows\\Themes\\TranscodedWallpaper";
    CoTaskMemFree(roaming);
    return p;
}

std::wstring FileStamp(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a))
        return L"-";
    return std::to_wstring(a.ftLastWriteTime.dwHighDateTime) + L"." + std::to_wstring(a.ftLastWriteTime.dwLowDateTime) + L"." +
           std::to_wstring(a.nFileSizeHigh) + L"." + std::to_wstring(a.nFileSizeLow);
}

struct Screen {
    RECT rect;
    std::wstring path;
};

std::vector<Screen> WallpaperScreens(IDesktopWallpaper& desktop)
{
    std::vector<Screen> screens;
    UINT count = 0;
    desktop.GetMonitorDevicePathCount(&count);
    screens.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        LPWSTR id = nullptr, path = nullptr;
        RECT r{};
        if (SUCCEEDED(desktop.GetMonitorDevicePathAt(i, &id)) && SUCCEEDED(desktop.GetMonitorRECT(id, &r)) && !IsRectEmpty(&r)) {
            desktop.GetWallpaper(id, &path);
            std::wstring p = path ? path : L"";
            if (p.empty() || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES)
                p = TranscodedWallpaper();
            screens.push_back({r, std::move(p)});
        }
        CoTaskMemFree(id);
        CoTaskMemFree(path);
    }
    return screens;
}

// One monitor's wallpaper as Windows lays it out, drawn into `canvas` (BGRA, width x height) at
// `target` (canvas px). Explorer's monitor rects can lag a display change: what falls off the canvas is left out.
bool Place(IWICImagingFactory* wic, const std::wstring& path, RECT target, DESKTOP_WALLPAPER_POSITION pos, uint8_t* canvas, int width, int height)
{
    const int stride = width * 4;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    winrt::com_ptr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder.put())) ||
        FAILED(decoder->GetFrame(0, frame.put())) || FAILED(wic->CreateFormatConverter(converter.put())) ||
        FAILED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    UINT iw = 0, ih = 0;
    converter->GetSize(&iw, &ih);
    int tw = target.right - target.left, th = target.bottom - target.top;
    if (!iw || !ih || tw <= 0 || th <= 0)
        return false;
    double sx = 1, sy = 1;
    switch (pos) {
    case DWPOS_FILL:
    case DWPOS_SPAN: sx = sy = std::max(double(tw) / iw, double(th) / ih); break;
    case DWPOS_FIT: sx = sy = std::min(double(tw) / iw, double(th) / ih); break;
    case DWPOS_STRETCH:
        sx = double(tw) / iw;
        sy = double(th) / ih;
        break;
    default: // centre, tile: the picture's own size
        break;
    }
    UINT sw = std::max(1u, UINT(std::lround(iw * sx))), sh = std::max(1u, UINT(std::lround(ih * sy)));
    winrt::com_ptr<IWICBitmapSource> source = converter.as<IWICBitmapSource>();
    if (sw != iw || sh != ih) {
        winrt::com_ptr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(scaler.put())) || FAILED(scaler->Initialize(converter.get(), sw, sh, WICBitmapInterpolationModeHighQualityCubic)))
            return false;
        source = scaler.as<IWICBitmapSource>();
    }
    // Copies the picture placed at (dx, dy) of the target, clipped to it.
    auto blit = [&](int dx, int dy) {
        int x0 = std::max({0, dx, int(-target.left)}), y0 = std::max({0, dy, int(-target.top)});
        int x1 = std::min({tw, dx + int(sw), width - int(target.left)}), y1 = std::min({th, dy + int(sh), height - int(target.top)});
        if (x1 <= x0 || y1 <= y0)
            return true;
        WICRect rc{x0 - dx, y0 - dy, x1 - x0, y1 - y0};
        uint8_t* at = canvas + size_t(target.top + y0) * size_t(stride) + size_t(target.left + x0) * 4;
        return SUCCEEDED(source->CopyPixels(&rc, UINT(stride), UINT(size_t(stride) * size_t(y1 - y0 - 1) + size_t(x1 - x0) * 4), at));
    };
    if (pos == DWPOS_TILE) {
        for (int y = 0; y < th; y += int(sh))
            for (int x = 0; x < tw; x += int(sw))
                if (!blit(x, y))
                    return false;
        return true;
    }
    return blit((tw - int(sw)) / 2, (th - int(sh)) / 2);
}

bool ExtractDesktopFrame(wgc::Direct3D11CaptureFramePool& pool, const wgd::Direct3D11::IDirect3DDevice& device, HWND desktop,
                         winrt::Windows::Graphics::SizeInt32& size, POINT& origin, wgc::Direct3D11CaptureFrame& outFrame,
                         winrt::com_ptr<ID3D11Texture2D>& outTex, RECT& outDirty)
{
    wgc::Direct3D11CaptureFrame latest{nullptr};
    while (auto f = pool.TryGetNextFrame()) {
        if (latest)
            latest.Close();
        latest = f;
    }
    if (!latest)
        return false;
    auto cs = latest.ContentSize();
    if (cs.Width <= 0 || cs.Height <= 0) {
        latest.Close();
        return false;
    }
    if (cs.Width != size.Width || cs.Height != size.Height) {
        size = cs; // the desktop changed size: later frames come at the new one
        pool.Recreate(device, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 1, size);
    }
    auto access = latest.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    if (FAILED(access->GetInterface(IID_PPV_ARGS(outTex.put())))) {
        latest.Close();
        return false;
    }
    RECT r{};
    GetWindowRect(desktop, &r);
    origin = POINT{r.left, r.top};
    // Where this frame differs from the last one; all of it when Windows cannot say.
    const RECT whole{r.left, r.top, r.left + size.Width, r.top + size.Height};
    outDirty = whole;
    try {
        auto regions = latest.DirtyRegions();
        if (regions.Size() > 0) {
            outDirty = RECT{LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN};
            for (const auto& d : regions)
                outDirty = RECT{std::min(outDirty.left, LONG(r.left + d.X)), std::min(outDirty.top, LONG(r.top + d.Y)),
                                std::max(outDirty.right, LONG(r.left + d.X + d.Width)), std::max(outDirty.bottom, LONG(r.top + d.Y + d.Height))};
        }
    } catch (const winrt::hresult_error&) {
        outDirty = whole;
    }
    outFrame = std::move(latest);
    return true;
}

} // namespace

DesktopBackdrop::DesktopBackdrop(const Gpu& gpu, HANDLE frameEvent) : gpu_(gpu), frameEvent_(frameEvent)
{
    auto dxgi = gpu.device.as<IDXGIDevice>();
    winrt::com_ptr<::IInspectable> inspectable;
    winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), inspectable.put()));
    device_ = inspectable.as<wgd::Direct3D11::IDirect3DDevice>();
}

DesktopBackdrop::~DesktopBackdrop()
{
    StopCapture();
    StopWallpaper();
}

void DesktopBackdrop::Update(const std::wstring& mode)
{
    const std::wstring want = mode == L"wallpaper" || mode == L"off" ? mode : L"desktop";
    if (want != mode_) {
        StopCapture();
        StopWallpaper();
        if (mode_ == L"off" || want == L"off" || want == L"wallpaper")
            texture_ = nullptr; // not a picture of what comes next
        mode_ = want;
        retryMs_ = 0;
        if (mode_ == L"wallpaper")
            StartWallpaper();
    }
    if (mode_ == L"desktop")
        UpdateCapture();
    std::unique_ptr<Picture> pic = TakePicture();
    if (pic && (mode_ == L"wallpaper" || !session_)) {
        D3D11_TEXTURE2D_DESC d{};
        if (texture_)
            texture_->GetDesc(&d);
        if (!texture_ || int(d.Width) != pic->width || int(d.Height) != pic->height) {
            texture_ = nullptr;
            D3D11_TEXTURE2D_DESC nd{UINT(pic->width), UINT(pic->height), 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, 0, 0, 0};
            if (FAILED(gpu_.device->CreateTexture2D(&nd, nullptr, texture_.put())))
                return;
        }
        gpu_.context->UpdateSubresource(texture_.get(), 0, nullptr, pic->pixels.data(), UINT(pic->width * 4), 0);
        origin_ = pic->origin;
        ++version_;
        Changed(RECT{LONG_MIN / 2, LONG_MIN / 2, LONG_MAX / 2, LONG_MAX / 2}); // a new wallpaper: everywhere
    }
}

void DesktopBackdrop::UpdateCapture()
{
    if (session_ && (events_->closed || !IsWindow(desktop_))) {
        Log(L"render: the desktop window went away; capturing it again soon");
        StopCapture();
        retryMs_ = ClockMs() + kRetryMs;
    }
    if (!session_ && (starting_ || ClockMs() >= retryMs_)) {
        if (StartCapture()) {
            StopWallpaper();
        } else {
            const double now = ClockMs();
            if (!starting_ && retryMs_ < now)
                retryMs_ = now + kRetryMs;
            if (!starting_ || now - startingSince_ >= kWallpaperFallbackMs)
                StartWallpaper();
        }
    }
    if (!session_)
        return;
    wgc::Direct3D11CaptureFrame frame{nullptr};
    winrt::com_ptr<ID3D11Texture2D> tex;
    RECT dirty{};
    const auto previousSize = size_;
    const auto previousOrigin = origin_;
    if (!ExtractDesktopFrame(pool_, device_, desktop_, size_, origin_, frame, tex, dirty))
        return;
    if (Store(tex.get())) {
        if (firstCapture_ || previousSize.Width != size_.Width || previousSize.Height != size_.Height || previousOrigin.x != origin_.x ||
            previousOrigin.y != origin_.y)
            dirty = RECT{LONG_MIN / 2, LONG_MIN / 2, LONG_MAX / 2, LONG_MAX / 2};
        firstCapture_ = false;
        Changed(dirty);
    }
    frame.Close();
}

void DesktopBackdrop::Changed(const RECT& rect)
{
    changes_.push_back({version_, rect});
    if (changes_.size() > 32)
        changes_.erase(changes_.begin());
}

bool DesktopBackdrop::ChangedSince(unsigned version, const RECT& area) const
{
    if (version == version_)
        return false;
    // Pictures older than what is kept: assume they changed it.
    if (changes_.empty() || changes_.front().version > version + 1)
        return true;
    RECT overlap;
    for (const Change& c : changes_)
        if (c.version > version && IntersectRect(&overlap, &c.rect, &area))
            return true;
    return false;
}

DesktopBackdrop::CaptureEvents::CaptureEvents(HANDLE frameEvent)
{
    winrt::check_bool(DuplicateHandle(GetCurrentProcess(), frameEvent, GetCurrentProcess(), wake.put(), 0, FALSE, DUPLICATE_SAME_ACCESS));
}

bool DesktopBackdrop::StartCapture()
{
    if (!starting_) {
        auto start = std::make_shared<Starting>();
        start->desktop = FindWindowW(L"Progman", nullptr);
        if (!start->desktop)
            return false;
        start->events = std::make_shared<CaptureEvents>(frameEvent_);
        starting_ = start;
        startingSince_ = ClockMs();
        std::thread([start, device = device_] {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            Starting s;
            try {
                auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
                winrt::check_hresult(interop->CreateForWindow(start->desktop, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(s.item)));
                s.size = s.item.Size();
                s.pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(device, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 1, s.size);
                s.pool.FrameArrived([events = start->events](auto&&, auto&&) { SetEvent(events->wake.get()); });
                s.session = s.pool.CreateCaptureSession(s.item);
                s.session.IsCursorCaptureEnabled(false);
                try {
                    s.session.IsBorderRequired(false);
                } catch (const winrt::hresult_error& e) {
                    Log(L"render: the desktop capture keeps its border (0x%08X)", static_cast<unsigned>(e.code()));
                }
                s.session.StartCapture();
                s.ok = true;
            } catch (const winrt::hresult_error& e) {
                s.error = e.code();
            }
            std::lock_guard g(start->lock);
            if (start->abandoned || !s.ok) {
                if (s.session)
                    s.session.Close();
                if (s.pool)
                    s.pool.Close();
            } else {
                start->item = std::move(s.item);
                start->pool = std::move(s.pool);
                start->session = std::move(s.session);
                start->size = s.size;
            }
            start->ok = s.ok;
            start->error = s.error;
            start->done = true;
            SetEvent(start->events->wake.get());
        }).detach();
        return false;
    }
    std::shared_ptr<Starting> start = starting_;
    std::lock_guard g(start->lock);
    if (!start->done) {
        if (ClockMs() - startingSince_ > 5000) {
            start->abandoned = true;
            starting_.reset();
            Log(L"render: the desktop window's capture did not start in 5 s; widgets use the wallpaper");
            retryMs_ = ClockMs() + 300000.0; // not every few seconds: it may never start on this system
        }
        return false;
    }
    starting_.reset();
    if (!start->ok) {
        Log(L"render: the desktop window cannot be captured (0x%08X); widgets use the wallpaper", static_cast<unsigned>(start->error));
        return false;
    }
    desktop_ = start->desktop;
    item_ = std::move(start->item);
    pool_ = std::move(start->pool);
    session_ = std::move(start->session);
    size_ = start->size;
    events_ = std::move(start->events);
    firstCapture_ = true;
    closedRevoker_ = item_.Closed(winrt::auto_revoke, [events = events_](auto&&, auto&&) {
        events->closed = true;
        SetEvent(events->wake.get());
    });
    Log(L"render: widgets' backdrop: the desktop window, %dx%d", size_.Width, size_.Height);
    return true;
}

void DesktopBackdrop::StopCapture()
{
    if (starting_) { // still starting: dropped when it is done, or now if it is done but not adopted
        std::lock_guard g(starting_->lock);
        starting_->abandoned = true;
        if (starting_->session)
            starting_->session.Close();
        if (starting_->pool)
            starting_->pool.Close();
        starting_->session = nullptr;
        starting_->pool = nullptr;
        starting_->item = nullptr;
    }
    starting_.reset();
    closedRevoker_.revoke();
    if (session_)
        session_.Close();
    if (pool_)
        pool_.Close();
    session_ = nullptr;
    pool_ = nullptr;
    item_ = nullptr;
    events_.reset();
}

bool DesktopBackdrop::Store(ID3D11Texture2D* frame)
{
    D3D11_TEXTURE2D_DESC fd{}, have{};
    frame->GetDesc(&fd);
    UINT w = std::min(fd.Width, UINT(size_.Width)), h = std::min(fd.Height, UINT(size_.Height));
    if (texture_)
        texture_->GetDesc(&have);
    if (!texture_ || have.Width != w || have.Height != h) {
        texture_ = nullptr;
        D3D11_TEXTURE2D_DESC d{w, h, 1, 1, fd.Format, {1, 0}, D3D11_USAGE_DEFAULT, 0, 0, 0};
        if (FAILED(gpu_.device->CreateTexture2D(&d, nullptr, texture_.put())))
            return false;
    }
    D3D11_BOX box{0, 0, 0, w, h, 1};
    gpu_.context->CopySubresourceRegion(texture_.get(), 0, 0, 0, 0, frame, 0, &box);
    ++version_;
    return true;
}

DesktopBackdrop::Wallpaper::Wallpaper(HANDLE frameEvent) : stop(CreateEventW(nullptr, TRUE, FALSE, nullptr))
{
    DuplicateHandle(GetCurrentProcess(), frameEvent, GetCurrentProcess(), &wake, 0, FALSE, DUPLICATE_SAME_ACCESS);
}

DesktopBackdrop::Wallpaper::~Wallpaper()
{
    for (HANDLE h : {stop, wake})
        if (h)
            CloseHandle(h);
}

void DesktopBackdrop::StartWallpaper()
{
    if (wallpaper_)
        return;
    wallpaper_ = std::make_shared<Wallpaper>(frameEvent_);
    worker_ = std::thread([work = wallpaper_] { WallpaperLoop(*work); });
    Log(L"render: widgets' backdrop: the wallpaper");
}

std::unique_ptr<DesktopBackdrop::Picture> DesktopBackdrop::TakePicture()
{
    if (!wallpaper_)
        return nullptr;
    std::lock_guard g(wallpaper_->lock);
    return std::move(wallpaper_->picture);
}

// 渲染线程不等待壁纸线程：它可能正在解码大图或等待 Explorer，收到停止信号后自行结束，共享状态随它释放。
void DesktopBackdrop::StopWallpaper()
{
    if (!wallpaper_)
        return;
    SetEvent(wallpaper_->stop);
    worker_.detach();
    wallpaper_.reset();
}

void DesktopBackdrop::WallpaperLoop(Wallpaper& work)
{
    SetThreadDescription(GetCurrentThread(), L"Atrium wallpaper");
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
        return;
    std::wstring composed; // what the last picture was made of
    bool composedOnce = false;
    do {
        winrt::com_ptr<IDesktopWallpaper> dw;
        winrt::com_ptr<IWICImagingFactory> wic;
        if (FAILED(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL, IID_PPV_ARGS(dw.put()))) ||
            FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()))))
            continue;
        DESKTOP_WALLPAPER_POSITION pos = DWPOS_FILL;
        COLORREF bg = 0;
        dw->GetPosition(&pos);
        dw->GetBackgroundColor(&bg);
        const auto screens = WallpaperScreens(*dw.get());
        RECT virt{GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), 0, 0};
        virt.right = virt.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        virt.bottom = virt.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
        std::wstring sig = std::to_wstring(int(pos)) + L"|" + std::to_wstring(bg) + L"|" + std::to_wstring(virt.left) + L"," + std::to_wstring(virt.top) +
                           L"," + std::to_wstring(virt.right) + L"," + std::to_wstring(virt.bottom);
        for (const Screen& s : screens)
            sig += L"|" + std::to_wstring(s.rect.left) + L"," + std::to_wstring(s.rect.top) + L"," + std::to_wstring(s.rect.right) + L"," +
                   std::to_wstring(s.rect.bottom) + L":" + s.path + L"@" + FileStamp(s.path);
        if (sig == composed || WaitForSingleObject(work.stop, 0) != WAIT_TIMEOUT)
            continue;
        auto pic = std::make_unique<Picture>();
        pic->width = virt.right - virt.left;
        pic->height = virt.bottom - virt.top;
        pic->origin = POINT{virt.left, virt.top};
        if (pic->width <= 0 || pic->height <= 0)
            continue;
        pic->pixels.resize(size_t(pic->width) * size_t(pic->height) * 4);
        for (size_t i = 0; i < pic->pixels.size(); i += 4) {
            pic->pixels[i] = GetBValue(bg);
            pic->pixels[i + 1] = GetGValue(bg);
            pic->pixels[i + 2] = GetRValue(bg);
            pic->pixels[i + 3] = 255;
        }
        bool ok = true;
        auto local = [&](RECT r) { return RECT{r.left - virt.left, r.top - virt.top, r.right - virt.left, r.bottom - virt.top}; };
        // A picture WIC cannot read (a format without its codec, a slideshow's file mid-change): the
        // copy Windows made of it for the desktop. Else the glass would show the background colour,
        // black by default: a black taskbar in remote-control mode.
        auto place = [&](const std::wstring& path, RECT target) {
            if (Place(wic.get(), path, target, pos, pic->pixels.data(), pic->width, pic->height))
                return true;
            const std::wstring transcoded = TranscodedWallpaper();
            return path != transcoded && Place(wic.get(), transcoded, target, pos, pic->pixels.data(), pic->width, pic->height);
        };
        if (pos == DWPOS_SPAN && !screens.empty())
            ok = place(screens[0].path, local(virt));
        else
            for (const Screen& s : screens)
                if (WaitForSingleObject(work.stop, 0) == WAIT_TIMEOUT)
                    ok &= place(s.path, local(s.rect));
        if (WaitForSingleObject(work.stop, 0) != WAIT_TIMEOUT)
            continue;
        if (!ok && composedOnce) {
            Log(L"render: a wallpaper could not be read; the last picture stays");
            composed = sig;
            continue;
        }
        for (size_t i = 3; i < pic->pixels.size(); i += 4)
            pic->pixels[i] = 255; // opaque, as the desktop is
        composed = sig;
        composedOnce = true;
        Log(L"render: wallpaper composed %dx%d (%zu screens, position %d)%s", pic->width, pic->height, screens.size(), int(pos),
            ok ? L"" : L", a picture could not be read");
        {
            std::lock_guard g(work.lock);
            work.picture = std::move(pic);
        }
        SetEvent(work.wake);
    } while (WaitForSingleObject(work.stop, kWallpaperPollMs) == WAIT_TIMEOUT);
    CoUninitialize();
}

ID3D11Texture2D* WallpaperCapture::Acquire()
{
    wallpaper_.Update(L"wallpaper");
    ID3D11Texture2D* picture = wallpaper_.Texture();
    if (!picture || wallpaper_.Version() == version_)
        return nullptr;
    version_ = wallpaper_.Version();
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(monitor_, &mi))
        return nullptr;
    const RECT m = mi.rcMonitor;
    const UINT w = UINT(m.right - m.left), h = UINT(m.bottom - m.top);
    D3D11_TEXTURE2D_DESC pd{}, have{};
    picture->GetDesc(&pd);
    if (texture_)
        texture_->GetDesc(&have);
    if (!texture_ || have.Width != w || have.Height != h || have.Format != pd.Format) {
        texture_ = nullptr;
        D3D11_TEXTURE2D_DESC d{w, h, 1, 1, pd.Format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (FAILED(gpu_.device->CreateTexture2D(&d, nullptr, texture_.put())))
            return nullptr;
    }
    // The monitor's part of the desktop's picture.
    const POINT o = wallpaper_.Origin();
    D3D11_BOX box{UINT(std::max(0L, m.left - o.x)), UINT(std::max(0L, m.top - o.y)), 0, 0, 0, 1};
    box.right = std::min(pd.Width, box.left + w);
    box.bottom = std::min(pd.Height, box.top + h);
    if (box.right <= box.left || box.bottom <= box.top)
        return nullptr;
    gpu_.context->CopySubresourceRegion(texture_.get(), 0, 0, 0, 0, picture, 0, &box);
    return texture_.get();
}

} // namespace atrium
