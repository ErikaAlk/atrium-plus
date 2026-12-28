#include "material.h"
#include "render/glass_tone.h"
#include "render/panel_glass_host.h"
#include "src/finder/finder.h"
#include <d2d1effects.h>
#include <memory>
#include <utility>
#include <winrt/Windows.Foundation.Metadata.h>

namespace finder_material {
namespace {
// 为折射准备带边距的窗口底色。菜单已经能采集到下方的访达窗口。
constexpr float kShadowDip = 8; // 工具栏按钮阴影的范围
struct ToolbarBackdrop {
    winrt::com_ptr<ID2D1DeviceContext> dc;
    winrt::com_ptr<ID2D1Effect> blur, saturation, tone;
    winrt::com_ptr<ID2D1SolidColorBrush> brush;
    winrt::com_ptr<ID3D11Texture2D> input, output;
    winrt::com_ptr<ID2D1Bitmap1> source, target;
    int width{}, height{};

    explicit ToolbarBackdrop(const atrium::Gpu& gpu) {
        winrt::com_ptr<ID2D1Factory1> factory;
        winrt::check_hresult(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,factory.put()));
        winrt::com_ptr<ID2D1Device> device;
        winrt::check_hresult(factory->CreateDevice(gpu.device.as<IDXGIDevice>().get(),device.put()));
        winrt::check_hresult(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,dc.put()));
        winrt::check_hresult(dc->CreateEffect(CLSID_D2D1GaussianBlur,blur.put()));
        winrt::check_hresult(blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE,D2D1_BORDER_MODE_HARD));
        // 与窗口背景（tahoe::Background）相同：饱和度之后按通道做伽马变换完成染色。
        winrt::check_hresult(dc->CreateEffect(CLSID_D2D1Saturation,saturation.put()));
        saturation->SetInputEffect(0,blur.get());
        winrt::check_hresult(dc->CreateEffect(CLSID_D2D1GammaTransfer,tone.put()));
        tone->SetInputEffect(0,saturation.get());
        winrt::check_hresult(tone->SetValue(D2D1_GAMMATRANSFER_PROP_ALPHA_DISABLE,TRUE));
        winrt::check_hresult(tone->SetValue(D2D1_GAMMATRANSFER_PROP_CLAMP_OUTPUT,TRUE));
        winrt::check_hresult(dc->CreateSolidColorBrush(D2D1::ColorF(0u),brush.put()));
    }
    void Resize(const atrium::Gpu& gpu,int w,int h) {
        if (width==w && height==h) return;
        width=w; height=h;
        D3D11_TEXTURE2D_DESC desc{UINT(w),UINT(h),1,1,DXGI_FORMAT_B8G8R8A8_UNORM,{1,0},D3D11_USAGE_DEFAULT,
                                 D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE};
        auto create = [&](auto& texture, auto& bitmap, D2D1_BITMAP_OPTIONS options) {
            texture=nullptr; bitmap=nullptr;
            winrt::check_hresult(gpu.device->CreateTexture2D(&desc,nullptr,texture.put()));
            auto properties=D2D1::BitmapProperties1(options,D2D1::PixelFormat(desc.Format,D2D1_ALPHA_MODE_IGNORE));
            winrt::check_hresult(dc->CreateBitmapFromDxgiSurface(texture.template as<IDXGISurface>().get(),&properties,bitmap.put()));
        };
        create(input,source,D2D1_BITMAP_OPTIONS_NONE);
        create(output,target,D2D1_BITMAP_OPTIONS_TARGET);
        blur->SetInput(0,source.get());
        dc->SetTarget(target.get());
    }
    void Update(const atrium::Gpu& gpu, atrium::GlassRenderer& glass, ID3D11Texture2D* frame,
                int x,int y,float sigma,const atrium::GlassTone& glassTone,D2D1_COLOR_F face) {
        D3D11_TEXTURE2D_DESC desc{};
        frame->GetDesc(&desc);
        const int margin=atrium::GlassRenderer::kPad+int(std::ceil(3*sigma));
        RECT roi{std::max(0,x-margin),std::max(0,y-margin),std::min(int(desc.Width),x+glass.Width()+margin),
                 std::min(int(desc.Height),y+glass.Height()+margin)};
        if (IsRectEmpty(&roi)) return;
        Resize(gpu,roi.right-roi.left,roi.bottom-roi.top);
        D3D11_BOX box{UINT(roi.left),UINT(roi.top),0,UINT(roi.right),UINT(roi.bottom),1};
        gpu.context->CopySubresourceRegion(input.get(),0,0,0,0,frame,0,&box);
        winrt::check_hresult(blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION,sigma));
        winrt::check_hresult(saturation->SetValue(D2D1_SATURATION_PROP_SATURATION,glassTone.vibrancy));
        const D2D1_GAMMATRANSFER_PROP props[3][3]{
            {D2D1_GAMMATRANSFER_PROP_RED_AMPLITUDE,D2D1_GAMMATRANSFER_PROP_RED_EXPONENT,D2D1_GAMMATRANSFER_PROP_RED_OFFSET},
            {D2D1_GAMMATRANSFER_PROP_GREEN_AMPLITUDE,D2D1_GAMMATRANSFER_PROP_GREEN_EXPONENT,D2D1_GAMMATRANSFER_PROP_GREEN_OFFSET},
            {D2D1_GAMMATRANSFER_PROP_BLUE_AMPLITUDE,D2D1_GAMMATRANSFER_PROP_BLUE_EXPONENT,D2D1_GAMMATRANSFER_PROP_BLUE_OFFSET}};
        for (int c=0;c<3;++c) {
            const auto t=glassTone.GammaTransfer(c);
            winrt::check_hresult(tone->SetValue(props[c][0],t.amplitude));
            winrt::check_hresult(tone->SetValue(props[c][1],t.exponent));
            winrt::check_hresult(tone->SetValue(props[c][2],t.offset));
        }
        dc->BeginDraw();
        dc->DrawImage(tone.get(),D2D1_INTERPOLATION_MODE_LINEAR,D2D1_COMPOSITE_MODE_SOURCE_COPY);
        const auto bounds=D2D1::RectF(0,0,float(width),float(height));
        brush->SetColor(face);
        dc->FillRectangle(bounds,brush.get());
        winrt::check_hresult(dc->EndDraw());
        glass.UpdateBackdrop(output.get(),x-roi.left,y-roi.top);
    }
};
struct Surface {
    HMONITOR monitor;
    winrt::handle frameEvent{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    atrium::Gpu gpu;
    std::unique_ptr<atrium::BackdropSource> source;
    atrium::GlassRenderer glass;
    std::unique_ptr<ToolbarBackdrop> backdrop;
    RECT previous{};
    bool dirty = true;
    HWND legacyExclusion{};
    Surface(HMONITOR display, int width, int height, bool toolbar, const atrium::Gpu& device)
        : monitor(display), gpu(device), glass(gpu, nullptr, width, height, false, false) {
        if (toolbar) backdrop=std::make_unique<ToolbarBackdrop>(gpu);
    }
    void StartCapture(HWND window) {
        static const bool sessionExclusion = winrt::Windows::Foundation::Metadata::ApiInformation::IsApiContractPresent(
            L"Windows.Foundation.UniversalApiContract", 19);
        if (sessionExclusion) {
            source = std::make_unique<atrium::MonitorCapture>(gpu, monitor, frameEvent.get(), window);
            return;
        }
        // 较早的 Windows 沿用桌面复制；上层菜单接手时释放下层窗口的排除标记。
        HRESULT why;
        bool elsewhere;
        legacyExclusion = window;
        atrium::SetCaptureExclusion(window, true);
        source = atrium::DuplicationCapture::Create(gpu, monitor, why, elsewhere);
        if (!source && !atrium::DuplicationCapture::Temporary(why)) {
            atrium::SetCaptureExclusion(window, false);
            source = std::make_unique<atrium::MonitorCapture>(gpu, monitor, frameEvent.get());
        }
    }
    void StopCapture() {
        source.reset();
        if (legacyExclusion) atrium::ClearCaptureExclusion(std::exchange(legacyExclusion, nullptr));
    }
    ~Surface() { StopCapture(); }
};
std::unique_ptr<Surface> surface;
std::map<HWND,std::unique_ptr<Surface>> menus;
std::vector<HWND> menuOrder;
std::vector<D2D1_RECT_F> controls;
D2D1_COLOR_F contentColor{};
atrium::Settings settings;
FILETIME modified{};
ULONGLONG checkAt = 0, retryAt = 0;
}
bool Enabled() { return atrium::LoadSettings().finder; }
float Radius() { return float(settings.cornerRadius); }
void Close() { surface.reset(); }

void Update(HWND window, std::unique_ptr<Surface>& slot, bool toolbar, int margin, float radius) {
    const auto now = GetTickCount64();
    if (toolbar && tahoe::IsDarkTheme() != atrium::GlassDark()) {
        // 玻璃跟随访达窗口的深浅色；重新读取设置以更新窗口背景。
        atrium::SetGlassDark(tahoe::IsDarkTheme());
        modified = {};
        checkAt = 0;
    }
    if (toolbar && now >= checkAt) {
        checkAt = now + 250;
        WIN32_FILE_ATTRIBUTE_DATA file{};
        if (GetFileAttributesExW(atrium::SettingsPath().c_str(), GetFileExInfoStandard, &file) &&
            CompareFileTime(&modified, &file.ftLastWriteTime)) {
            modified = file.ftLastWriteTime;
            settings = atrium::LoadSettings();
            tahoe::Background(window, float(atrium::BlurSigmaDip(settings.blur)), atrium::ToneFor(settings, atrium::GlassDark()));
            if (!settings.finder) { PostMessageW(window, WM_CLOSE, 0, 0); return; }
            if (surface) surface->dirty = true;
            InvalidateRect(window, nullptr, FALSE);
        }
    }
    bool hidden = IsIconic(window) || !IsWindowVisible(window);
    if (slot && slot->source) slot->source->SetPaused(hidden);
    if (hidden || now < retryAt) return;
    RECT rect{};
    GetClientRect(window, &rect);
    const auto scale = GetDpiForWindow(window)/96.f;
    if (toolbar) {
        if (controls.empty()) return;
        float bottom = 0;
        for (const auto& r : controls) bottom = std::max(bottom,r.bottom);
        rect.bottom = std::min(rect.bottom,LONG(std::ceil((bottom+kShadowDip)*scale)));
    }
    const int width = rect.right, height = rect.bottom;
    if (!width || !height) return;
    MapWindowPoints(window, nullptr, reinterpret_cast<POINT*>(&rect), 2);
    HMONITOR display = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    if (slot && slot->monitor != display) slot.reset();
    bool attach = !slot;
    if (!slot) {
        auto gpu = surface && surface->monitor == display ? surface->gpu : atrium::Gpu::ForMonitor(display);
        slot = std::make_unique<Surface>(display, width, height, toolbar, gpu);
    }
    auto& s = *slot;
    if (!s.source) s.StartCapture(window);
    if (!s.source || s.source->Lost()) {
        slot.reset();
        retryAt = now + 500;
        return;
    }
    if (s.glass.Width() != width || s.glass.Height() != height) {
        s.glass.Resize(width, height);
        attach = true;
        s.dirty = true;
    }
    if (toolbar && attach) tahoe::ToolbarSurface(window,s.glass.SwapChain(),float(width),float(height));
    if (auto frame = s.source->Acquire()) {
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(display, &info);
        const int x=rect.left-info.rcMonitor.left, y=rect.top-info.rcMonitor.top;
        if (toolbar) s.backdrop->Update(s.gpu, s.glass, frame, x, y, float(atrium::BlurSigmaDip(settings.blur)) * scale,
                                        atrium::ToneFor(settings, atrium::GlassDark()), contentColor);
        else s.glass.UpdateBackdrop(frame,x,y);
        s.source->Release();
        s.dirty |= !EqualRect(&s.previous, &rect);
        s.previous = rect;
    }
    if (auto readback = s.glass.Poll()) s.dirty |= readback->changed;
    if (!s.glass.HasBackdrop() || !s.dirty || !s.glass.Ready()) return;
    auto params = atrium::ParamsFor(settings, scale, 0.f, atrium::MaterialSurface::Global, atrium::GlassScene::Menu);
    std::vector<atrium::GlassParams> shapes;
    if (toolbar) {
        // 色调与菜单相同。按钮贴在窗口上，去掉深色轮廓，阴影收窄。
        params.flatFace = 1.f;
        params.outlineSide = params.outlineEnds = 0.f;
        params.rimSide = 0.6f;
        params.inset = kShadowDip*scale;
        params.shadow = 0.10f;
        params.shadowSigma = 2.5f*scale;
        params.shadowDy = 1.f*scale;
        for (const auto& r : controls) {
            params.shapeL=r.left*scale; params.shapeT=r.top*scale;
            params.shapeR=r.right*scale; params.shapeB=r.bottom*scale;
            params.radius=(params.shapeB-params.shapeT)/2;
            shapes.push_back(params);
        }
    } else {
        params.inset=float(margin);
        params.radius=radius;
        shapes.push_back(params);
    }
    const bool first = !s.glass.HasPresented();
    if (s.glass.Present(shapes, {})) {
        s.dirty = false;
        if (first) ::Log(L"%ls玻璃已显示，形状数 %zu", toolbar ? L"工具栏" : L"菜单",shapes.size());
    }
    else slot.reset();
}
void Toolbar(const std::vector<D2D1_RECT_F>& shapes) {
    if (shapes.size()==controls.size() && (shapes.empty() || !memcmp(shapes.data(),controls.data(),shapes.size()*sizeof(D2D1_RECT_F)))) return;
    controls=shapes;
    if (surface) surface->dirty=true;
}
void ContentColor(D2D1_COLOR_F color) {
    if (memcmp(&contentColor,&color,sizeof(color))==0) return;
    contentColor=color;
    if (surface) surface->dirty=true;
}
void Draw(HWND window) {
    if (menus.empty()) Update(window,surface,true,0,0);
}
IUnknown* Menu(HWND window,int margin,float radius) {
    if (!menus.contains(window)) {
        auto& below = menuOrder.empty() ? surface : menus.at(menuOrder.back());
        if (below) below->StopCapture();
        menuOrder.push_back(window);
    } else if (menuOrder.back()!=window) return nullptr;
    Update(window,menus[window],false,margin,radius);
    const auto& menu = menus.at(window);
    return menu && menu->glass.HasPresented() ? menu->glass.SwapChain() : nullptr;
}
void CloseMenu(HWND window) {
    if (menus.erase(window)) std::erase(menuOrder,window);
}
}
