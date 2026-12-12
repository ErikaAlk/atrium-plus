#include "ui/desktop_widgets.h"
#include "ui/widget_stacking.h"

#include "localization.h"

#include "clock.h"
#include "log.h"
#include "motion.h"
#include "settings.h"
#include "../posted.h"

#include <dwmapi.h>
#include <imm.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <windowsx.h>

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>

#include <algorithm>
#include <cmath>
#include <random>

namespace json = winrt::Windows::Data::Json;

namespace atrium {

namespace {

constexpr float kGrip = 30; // DIP: the corner that resizes a widget when dragged
constexpr double kGlideMs = 240;
constexpr UINT_PTR kTickTimer = 1, kGlideTimer = 3, kSafetyTimer = 4, kCaretTimer = 5, kSaveTimer = 6;
constexpr UINT kCaretMs = 530, kSaveMs = 800;
constexpr ULONGLONG kPhotoMs = 10 * 60 * 1000; // a new photo every ten minutes
constexpr size_t kMaxNoteText = 8192, kMaxReminderText = 512;
constexpr const wchar_t* kHostClass = L"AtriumWidgetsHost";
constexpr UINT WM_WIDGET_REMOVE = WM_APP + 1;    // lParam Widget*: removed once its own message is done
constexpr UINT WM_WIDGET_RESTACK = WM_APP + 2;   // a burst of window events, one restack
constexpr UINT WM_WIDGET_PHOTO = WM_APP + 3;     // lParam PhotoRead*: a photo was read
constexpr UINT WM_WIDGET_WEATHER = WM_APP + 4;   // a new forecast (WeatherSource::Latest)
constexpr UINT WM_WIDGET_BLUETOOTH = WM_APP + 5; // the Bluetooth batteries changed (BluetoothBatteries::Latest)
constexpr UINT WM_WIDGET_INVALID_LAYOUT = WM_APP + 6;

DesktopWidgets* g_widgets = nullptr; // the WinEvent hook's way back

struct KindName {
    WidgetKind kind;
    const wchar_t* name;
};
const KindName kKinds[] = {{WidgetKind::Clock, L"clock"},         {WidgetKind::Calendar, L"calendar"}, {WidgetKind::Battery, L"battery"},
                           {WidgetKind::Digital, L"digital"},     {WidgetKind::System, L"system"},     {WidgetKind::Notes, L"notes"},
                           {WidgetKind::Reminders, L"reminders"}, {WidgetKind::Photos, L"photos"},     {WidgetKind::Weather, L"weather"},
                           {WidgetKind::Bluetooth, L"bluetooth"}, {WidgetKind::Network, L"network"}};

const wchar_t* NameOf(WidgetKind k)
{
    const auto* it = std::ranges::find(kKinds, k, &KindName::kind);
    return it != std::end(kKinds) ? it->name : L"clock";
}
bool ParseKind(const std::wstring& s, WidgetKind& k)
{
    const auto* it = std::ranges::find(kKinds, s, &KindName::name);
    return it != std::end(kKinds) ? (k = it->kind, true) : false;
}
const wchar_t* SizeName(WidgetSize s) { return s == WidgetSize::Small ? L"small" : s == WidgetSize::Medium ? L"medium" : L"large"; }
WidgetSize ParseSize(const std::wstring& s) { return s == L"large" ? WidgetSize::Large : s == L"medium" ? WidgetSize::Medium : WidgetSize::Small; }
bool Editable(WidgetKind k) { return k == WidgetKind::Notes || k == WidgetKind::Reminders; }
bool Resizable(WidgetKind k) { return WidgetSupports(k, WidgetSize::Medium) || WidgetSupports(k, WidgetSize::Large); }

std::wstring LayoutPath()
{
    std::wstring p = SettingsPath();
    return p.substr(0, p.find_last_of(L'\\')) + L"\\widgets.json";
}

std::wstring ClampText(std::wstring s, size_t max) { return s.size() <= max ? s : s.substr(0, max - (max && IS_HIGH_SURROGATE(s[max - 1]) ? 1 : 0)); }

// Use the first representative city for the Windows zone in the clock gallery.
std::wstring LocalCity()
{
    DYNAMIC_TIME_ZONE_INFORMATION tz{};
    if (GetDynamicTimeZoneInformation(&tz) != TIME_ZONE_ID_INVALID)
        for (const WorldCity& city : WorldCities())
            if (wcscmp(city.zone, tz.TimeZoneKeyName) == 0)
                return city.name;
    return L"Local";
}

std::wstring PicturesFolder()
{
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &path)))
        out = path;
    CoTaskMemFree(path);
    return out;
}

// The pictures of a folder and its subfolders (two levels, a few thousand at most).
void ListPhotos(const std::wstring& dir, std::vector<std::wstring>& out, int depth = 0)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L".." || (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth < 2)
                ListPhotos(dir + L"\\" + name, out, depth + 1);
            continue;
        }
        size_t dot = name.find_last_of(L'.');
        if (dot == std::wstring::npos)
            continue;
        std::wstring ext = name.substr(dot);
        std::ranges::transform(ext, ext.begin(), ::towlower);
        static constexpr const wchar_t* kExts[] = {L".jpg", L".jpeg", L".png", L".bmp", L".gif", L".webp", L".heic", L".tif", L".tiff"};
        if (std::ranges::find(kExts, ext) != std::end(kExts))
            out.push_back(dir + L"\\" + name);
    } while (out.size() < 5000 && FindNextFileW(h, &fd));
    FindClose(h);
}

// A photo cropped to fill w x h px (centred) and turned upright, premultiplied BGRA.
IconImage ReadPhoto(const std::wstring& path, UINT w, UINT h)
{
    IconImage out;
    winrt::com_ptr<IWICImagingFactory> f;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(f.put()))) ||
        FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder.put())) ||
        FAILED(decoder->GetFrame(0, frame.put())))
        return out;
    winrt::com_ptr<IWICBitmapSource> src = frame;
    // The camera's orientation (EXIF): phone pictures are often stored sideways.
    WICBitmapTransformOptions turn = WICBitmapTransformRotate0;
    winrt::com_ptr<IWICMetadataQueryReader> meta;
    if (SUCCEEDED(frame->GetMetadataQueryReader(meta.put()))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(meta->GetMetadataByName(L"System.Photo.Orientation", &v)) && v.vt == VT_UI2)
            turn = v.uiVal == 3 ? WICBitmapTransformRotate180 :
                   v.uiVal == 6 ? WICBitmapTransformRotate90 :
                   v.uiVal == 8 ? WICBitmapTransformRotate270 :
                                  WICBitmapTransformRotate0;
        PropVariantClear(&v);
    }
    if (turn != WICBitmapTransformRotate0) {
        winrt::com_ptr<IWICBitmapFlipRotator> rot;
        if (SUCCEEDED(f->CreateBitmapFlipRotator(rot.put())) && SUCCEEDED(rot->Initialize(src.get(), turn)))
            src = rot;
    }
    UINT sw = 0, sh = 0;
    if (FAILED(src->GetSize(&sw, &sh)) || !sw || !sh)
        return out;
    double k = std::max(double(w) / sw, double(h) / sh);
    UINT cw = std::min(sw, UINT(std::lround(w / k))), ch = std::min(sh, UINT(std::lround(h / k)));
    WICRect crop{INT((sw - cw) / 2), INT((sh - ch) / 2), INT(cw), INT(ch)};
    winrt::com_ptr<IWICBitmapClipper> clip;
    winrt::com_ptr<IWICBitmapScaler> scale;
    winrt::com_ptr<IWICFormatConverter> conv;
    if (FAILED(f->CreateBitmapClipper(clip.put())) || FAILED(clip->Initialize(src.get(), &crop)) || FAILED(f->CreateBitmapScaler(scale.put())) ||
        FAILED(scale->Initialize(clip.get(), w, h, WICBitmapInterpolationModeHighQualityCubic)) || FAILED(f->CreateFormatConverter(conv.put())) ||
        FAILED(conv->Initialize(scale.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return out;
    out.bgra.resize(size_t(w) * h * 4);
    if (FAILED(conv->CopyPixels(nullptr, w * 4, UINT(out.bgra.size()), out.bgra.data()))) {
        out.bgra.clear();
        return out;
    }
    out.width = int(w);
    out.height = int(h);
    return out;
}

struct PhotoRead {
    void* widget;
    unsigned gen;
    std::wstring path;
    IconImage image;
};

} // namespace

DesktopWidgets::DesktopWidgets(HINSTANCE instance)
    : instance_(instance),
      host_([instance] {
          WNDCLASSEXW wc{sizeof(wc)};
          wc.lpfnWndProc = HostProc;
          wc.hInstance = instance;
          wc.lpszClassName = kHostClass;
          RegisterClassExW(&wc);
        // A hidden top-level window: timers, display changes, the menu's owner.
          return CreateWindowExW(WS_EX_TOOLWINDOW, kHostClass, L"Atrium Widgets", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
      }()),
      network_(std::make_unique<NetworkMonitor>())
{
    g_widgets = this;
    SetWindowLongPtrW(host_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    world_.city = LocalCity();
    world_.lunar = &lunar_;
    world_.network = network_.get();
}

void DesktopWidgets::SetMaterial(WidgetMaterial material)
{
    if (material == material_)
        return;
    material_ = material;
    for (auto& w : widgets_)
        if (w->surface) {
            w->surface->SetGlassless(material_ == WidgetMaterial::Color);
            w->surface->Invalidate();
        }
}

void DesktopWidgets::ReloadLanguage()
{
    if (weather_)
        weather_->Refresh();
    for (auto& w : widgets_)
        if (w->surface)
            w->surface->Invalidate();
}

DesktopWidgets::~DesktopWidgets()
{
    SetEnabled(false);
    weather_.reset();
    bluetooth_.reset();
    {
        std::lock_guard g(photoMu_);
        photoStop_ = true;
        photoJobs_.clear();
    }
    photoCv_.notify_one();
    if (photoWorker_.joinable())
        photoWorker_.join();
    if (host_)
        DestroyWindow(host_);
    g_widgets = nullptr;
}

void DesktopWidgets::SetEnabled(bool on)
{
    if (on == enabled_)
        return;
    enabled_ = on;
    if (on) {
        if (!Load()) {
            Log(L"widgets: cannot read layout, original file kept: %s", LayoutPath().c_str());
            PostMessageW(host_, WM_WIDGET_INVALID_LAYOUT, 0, 0);
            return;
        }
        const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
        hook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, OnWinEvent, 0, 0, flags);
        minHook_ = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, OnWinEvent, 0, 0, flags);
        // A window that appears without taking the foreground, or uncloaks
        // after it did (WinUI), must also send raised widgets back down.
        showHook_ = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, nullptr, OnWinEvent, 0, 0, flags);
        uncloakHook_ = SetWinEventHook(EVENT_OBJECT_UNCLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr, OnWinEvent, 0, 0, flags);
        SetTimer(host_, kSafetyTimer, 3000, nullptr);
        Log(L"widgets: on (%zu)", widgets_.size());
    } else {
        for (HWINEVENTHOOK* h : {&hook_, &minHook_, &showHook_, &uncloakHook_})
            if (*h)
                UnhookWinEvent(std::exchange(*h, nullptr));
        KillTimer(host_, kSafetyTimer);
        KillTimer(host_, kGlideTimer);
        KillTimer(host_, kCaretTimer);
        if (KillTimer(host_, kSaveTimer))
            Save(); // typing not saved yet
        Clear();
        layoutLoaded_ = false;
        UpdateSources();
        Log(L"widgets: off");
    }
}

void DesktopWidgets::OnShellRestart()
{
    wasShowDesktop_ = false;
    Restack();
}

// ---- layout ------------------------------------------------------------------

void DesktopWidgets::SetStatus(const SystemStatus& status)
{
    bool batteryChanged =
        world_.status.battery != status.battery || world_.status.batteryPercent != status.batteryPercent || world_.status.charging != status.charging;
    world_.status = status;
    if (batteryChanged)
        for (auto& widget : widgets_)
            if (widget->kind == WidgetKind::Battery && widget->surface)
                widget->surface->Invalidate();
}

WidgetGrid DesktopWidgets::Grid() const
{
    MONITORINFO mi{sizeof(mi)};
    HMONITOR m = monitor_;
    if (!m || !GetMonitorInfoW(m, &mi)) {
        m = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        GetMonitorInfoW(m, &mi);
    }
    return {mi.rcWork, PopupScale(mi.rcWork), barEdge_, onRight_};
}

void DesktopWidgets::PlaceAll(bool glide)
{
    if (!enabled_ || widgets_.empty())
        return;
    const auto grid = Grid();
    for (auto& w : widgets_)
        Place(*w, glide, grid);
    if (!glide)
        Restack();
}

bool DesktopWidgets::Fits(const WidgetGrid& grid, int col, int row, WidgetSize size, const Widget* except) const
{
    if (col < 0 || row < 0 || col > grid.cols - WidgetCols(size) || row > grid.rows - WidgetRows(size))
        return false;
    return std::ranges::none_of(widgets_, [&](const auto& w) {
        return w.get() != except && col < w->col + WidgetCols(w->size) && w->col < col + WidgetCols(size) && row < w->row + WidgetRows(w->size) &&
               w->row < row + WidgetRows(size);
    });
}

bool DesktopWidgets::FreeCellNear(const WidgetGrid& grid, float col, float row, WidgetSize size, const Widget* except, int& outCol, int& outRow) const
{
    float best = 1e9f;
    for (int r = 0; r <= grid.rows - WidgetRows(size); ++r)
        for (int c = 0; c <= grid.cols - WidgetCols(size); ++c) {
            if (!Fits(grid, c, r, size, except))
                continue;
            float d = (float(c) - col) * (float(c) - col) + (float(r) - row) * (float(r) - row);
            if (d < best) {
                best = d;
                outCol = c;
                outRow = r;
            }
        }
    return best < 1e9f;
}

static bool ReadReminders(const json::JsonArray& items, WidgetContent& content)
{
    for (const auto& value : items) {
        if (value.ValueType() != json::JsonValueType::Object)
            return false;
        const auto item = value.GetObject();
        if (!item.HasKey(L"text") || item.GetNamedValue(L"text").ValueType() != json::JsonValueType::String)
            return false;
        const auto text = item.GetNamedString(L"text");
        const bool hasDone = item.HasKey(L"done");
        if (text.empty() || text.size() > kMaxReminderText || item.Size() != (hasDone ? 2u : 1u) ||
            (hasDone && item.GetNamedValue(L"done").ValueType() != json::JsonValueType::Boolean))
            return false;
        content.items.push_back({std::wstring(text), hasDone && item.GetNamedBoolean(L"done")});
    }
    return true;
}

static bool ReadPlacement(const json::JsonObject& entry, WidgetPlacement& w)
{
    using Type = json::JsonValueType;
    if (!entry.HasKey(L"kind") || entry.GetNamedValue(L"kind").ValueType() != Type::String ||
        (entry.HasKey(L"size") && entry.GetNamedValue(L"size").ValueType() != Type::String))
        return false;
    const std::wstring size(entry.GetNamedString(L"size", L"small"));
    if (!DesktopWidgets::ParseNames(std::wstring(entry.GetNamedString(L"kind")), size, w.kind, w.size) || size != SizeName(w.size) ||
        !WidgetSupports(w.kind, w.size))
        return false;
    for (const auto& field : entry) {
        const auto key = field.Key();
        const auto v = field.Value();
        if (key == L"kind" || key == L"size")
            continue;
        if (key == L"col" || key == L"row") {
            if (v.ValueType() != Type::Number)
                return false;
            const double n = v.GetNumber();
            if (n < 0 || n > INT_MAX || n != std::trunc(n))
                return false;
            (key == L"col" ? w.col : w.row) = int(n);
        } else if (key == L"text" && w.kind == WidgetKind::Notes && v.ValueType() == Type::String && v.GetString().size() <= kMaxNoteText) {
            w.content.text = v.GetString();
        } else if (key == L"folder" && w.kind == WidgetKind::Photos && v.ValueType() == Type::String) {
            w.content.folder = v.GetString();
        } else if (key == L"items" && w.kind == WidgetKind::Reminders && v.ValueType() == Type::Array) {
            if (!ReadReminders(v.GetArray(), w.content))
                return false;
        } else if (key == L"cities" && v.ValueType() == Type::Array) {
            for (const auto& city : v.GetArray()) {
                if (city.ValueType() != Type::String)
                    return false;
                w.content.cities.emplace_back(CanonicalCity(std::wstring(city.GetString())));
            }
        } else {
            return false;
        }
    }
    return true;
}

std::optional<std::vector<WidgetPlacement>> ReadWidgetLayout(const std::wstring& path)
{
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND)
        return std::vector<WidgetPlacement>{{WidgetKind::Clock, WidgetSize::Small, 0, 0},
                                            {WidgetKind::Battery, WidgetSize::Small, 1, 0},
                                            {WidgetKind::Calendar, WidgetSize::Medium, 0, 1},
                                            {WidgetKind::Clock, WidgetSize::Medium, 0, 2}};
    json::JsonObject root{nullptr};
    if (!json::JsonObject::TryParse(ReadTextFile(path), root) || root.Size() != 1 || !root.HasKey(L"widgets") ||
        root.GetNamedValue(L"widgets").ValueType() != json::JsonValueType::Array)
        return std::nullopt;
    std::vector<WidgetPlacement> items;
    for (const auto& value : root.GetNamedArray(L"widgets")) {
        if (value.ValueType() != json::JsonValueType::Object || !ReadPlacement(value.GetObject(), items.emplace_back()))
            return std::nullopt;
    }
    return items;
}

bool DesktopWidgets::Load()
{
    auto layout = ReadWidgetLayout(LayoutPath());
    if (!layout)
        return false;
    const auto grid = Grid();
    unplaced_.clear();
    for (auto& item : *layout) {
        auto& [kind, size, col, row, content] = item;
        if (Fits(grid, col, row, size, nullptr) || FreeCellNear(grid, float(col), float(row), size, nullptr, col, row))
            Create(std::move(item));
        else
            unplaced_.push_back(std::move(item));
    }
    layoutLoaded_ = true;
    Build(grid);
    return true;
}

void DesktopWidgets::Save() const
{
    if (!layoutLoaded_)
        return;
    json::JsonArray list;
    auto append = [&](const WidgetPlacement* w) {
        json::JsonObject e;
        e.SetNamedValue(L"kind", json::JsonValue::CreateStringValue(NameOf(w->kind)));
        e.SetNamedValue(L"size", json::JsonValue::CreateStringValue(SizeName(w->size)));
        e.SetNamedValue(L"col", json::JsonValue::CreateNumberValue(w->col));
        e.SetNamedValue(L"row", json::JsonValue::CreateNumberValue(w->row));
        const WidgetContent& c = w->content;
        if (w->kind == WidgetKind::Notes)
            e.SetNamedValue(L"text", json::JsonValue::CreateStringValue(c.text));
        if (w->kind == WidgetKind::Reminders) {
            json::JsonArray items;
            for (const Reminder& r : c.items) {
                if (r.text.empty())
                    continue; // one being typed
                json::JsonObject io;
                io.SetNamedValue(L"text", json::JsonValue::CreateStringValue(r.text));
                io.SetNamedValue(L"done", json::JsonValue::CreateBooleanValue(r.done));
                items.Append(io);
            }
            e.SetNamedValue(L"items", items);
        }
        if (w->kind == WidgetKind::Photos && !c.folder.empty())
            e.SetNamedValue(L"folder", json::JsonValue::CreateStringValue(c.folder));
        if (!c.cities.empty()) {
            json::JsonArray cities;
            for (const std::wstring& city : c.cities)
                cities.Append(json::JsonValue::CreateStringValue(city));
            e.SetNamedValue(L"cities", cities);
        }
        list.Append(e);
    };
    for (const auto& w : widgets_)
        append(w.get());
    for (const auto& w : unplaced_)
        append(&w);
    json::JsonObject o;
    o.SetNamedValue(L"widgets", list);
    if (!WriteTextFile(LayoutPath(), std::wstring(o.Stringify())))
        Log(L"widgets: could not save the layout");
}

void DesktopWidgets::SaveSoon() { SetTimer(host_, kSaveTimer, kSaveMs, nullptr); }

void DesktopWidgets::Build(const WidgetGrid& grid)
{
    UpdateSources();
    for (auto& wp : widgets_) {
        Widget& w = *wp;
        if (w.surface)
            continue;
        // Notes and reminders take the keyboard: their windows can be activated.
        w.surface = std::make_unique<Surface>(instance_, L"Atrium Widget", Editable(w.kind), 14.f, true);
        w.surface->SetRadius(kWidgetRadius);
        w.surface->SetGlassless(material_ == WidgetMaterial::Color); // its own face, no glass under it
        w.surface->paint = [this, &w](Canvas& c) { Paint(w, c); };
        w.surface->message = [this, &w](UINT m, WPARAM wp2, LPARAM lp, LRESULT& r) { return Message(w, m, wp2, lp, r); };
        Place(w, false, grid);
        if (w.kind == WidgetKind::Photos)
            LoadPhoto(w, true);
    }
    Restack();
}

void DesktopWidgets::Clear()
{
    for (auto& w : widgets_)
        if (w->surface)
            w->surface->Hide(false);
    widgets_.clear();
}

void DesktopWidgets::Place(Widget& w, bool glide, const WidgetGrid& grid)
{
    if (!w.surface)
        return;
    RECT to = grid.CellRect(w.col, w.row, w.size);
    if (!w.surface->Visible()) {
        w.surface->Show(to, false, POINT{(to.left + to.right) / 2, (to.top + to.bottom) / 2}, true);
        return;
    }
    if (!glide) {
        w.glideMs = 0;
        w.surface->Move(to);
        return;
    }
    RECT current = w.surface->Rect();
    if (current.right - current.left != to.right - to.left || current.bottom - current.top != to.bottom - to.top)
        w.surface->ReserveResize(D2D1::SizeF(WidgetWidth(WidgetSupports(w.kind, WidgetSize::Medium) ? WidgetSize::Medium : WidgetSize::Small),
                                             WidgetHeight(WidgetSupports(w.kind, WidgetSize::Large) ? WidgetSize::Large : WidgetSize::Small)));
    w.glideFrom = w.surface->Rect();
    w.glideTo = to;
    w.glideMs = ClockMs();
    SetTimer(host_, kGlideTimer, 8, nullptr);
}

void DesktopWidgets::Glide()
{
    bool any = false;
    double now = ClockMs();
    for (auto& w : widgets_) {
        if (w->glideMs <= 0 || !w->surface)
            continue;
        float k = motion::EaseOut(float((now - w->glideMs) / kGlideMs));
        // Size changes too (a widget made larger or smaller).
        auto lerp = [&](LONG a, LONG b) { return LONG(std::lround(float(a) + float(b - a) * k)); };
        RECT r{lerp(w->glideFrom.left, w->glideTo.left), lerp(w->glideFrom.top, w->glideTo.top), lerp(w->glideFrom.right, w->glideTo.right),
               lerp(w->glideFrom.bottom, w->glideTo.bottom)};
        w->surface->Move(r);
        if (k >= 1) {
            w->glideMs = 0;
            if (!w->resizing)
                w->surface->ReserveResize(D2D1::SizeF());
        } else
            any = true;
    }
    if (!any)
        KillTimer(host_, kGlideTimer);
}

bool DesktopWidgets::Add(WidgetKind kind, WidgetSize size)
{
    if (!layoutLoaded_)
        return false;
    if (!WidgetSupports(kind, size))
        size = WidgetSize::Small;
    int c = 0, r = 0;
    const auto grid = Grid();
    if (!FreeCellNear(grid, 0, 0, size, nullptr, c, r)) {
        Log(L"widgets: no room for another");
        return false;
    }
    Create({kind, size, c, r});
    Build(grid);
    Save();
    Log(L"widgets: added %s %s at %d,%d", NameOf(kind), SizeName(size), c, r);
    return true;
}

bool DesktopWidgets::ParseNames(const std::wstring& kind, const std::wstring& size, WidgetKind& outKind, WidgetSize& outSize)
{
    outSize = ParseSize(size);
    return ParseKind(kind, outKind);
}

void DesktopWidgets::Remove(Widget& w)
{
    // Its window may be handling the message that asked for this.
    PostMessageW(host_, WM_WIDGET_REMOVE, 0, reinterpret_cast<LPARAM>(&w));
}

void DesktopWidgets::RemoveNow(Widget& w)
{
    auto it = std::ranges::find_if(widgets_, [&](const auto& p) { return p.get() == &w; });
    if (it == widgets_.end())
        return;
    std::unique_ptr<Widget> gone = std::move(*it);
    widgets_.erase(it);
    UpdateSources();
    if (gone->surface)
        gone->surface->Hide(false);
    Save();
    Log(L"widgets: removed %s", NameOf(gone->kind));
}

void DesktopWidgets::Resize(Widget& w, WidgetSize size)
{
    if (w.size == size || !WidgetSupports(w.kind, size))
        return;
    int c = w.col, r = w.row;
    const auto grid = Grid();
    if (!Fits(grid, c, r, size, &w) && !FreeCellNear(grid, float(c), float(r), size, &w, c, r))
        return;
    w.size = size;
    w.col = c;
    w.row = r;
    Place(w, true, grid);
    w.surface->Invalidate();
    if (w.kind == WidgetKind::Photos)
        LoadPhoto(w, false); // the same photo, cropped for the new size
    Save();
}

int DesktopWidgets::GripAt(const Widget& w, POINT screen) const
{
    if (!w.surface || !Resizable(w.kind))
        return 0;
    RECT r = w.surface->Rect();
    int g = int(std::lround(kGrip * w.surface->Scale()));
    if (screen.y < r.bottom - g || !PtInRect(&r, screen))
        return 0;
    return screen.x < r.left + g ? -1 : screen.x >= r.right - g ? 1 : 0;
}

// Dragging the grip: the size whose corner is nearest the pointer, among those the widget has
// and that fit where it stands; it glides there at once, as the sizes of the menu do.
void DesktopWidgets::DragSize(Widget& w, POINT screen)
{
    const auto grid = Grid();
    float s = grid.scale;
    const RECT& d = w.downRect; // the edges that stay: the top, and the side away from the grip
    float width = float(w.growLeft ? d.right - screen.x : screen.x - d.left) / s;
    float height = float(screen.y - d.top) / s;
    const float half = kWidgetCell + (kWidgetGap + kWidgetCell) / 2; // between one cell and two
    WidgetSize size = height > half ? WidgetSize::Large : width > half ? WidgetSize::Medium : WidgetSize::Small;
    if (size == WidgetSize::Large && !WidgetSupports(w.kind, size))
        size = WidgetSize::Medium;
    if (!WidgetSupports(w.kind, size))
        size = WidgetSize::Small;
    // The column that keeps the fixed side where it was (near the middle a size may be placed
    // from the other edge, CellRect): within half a cell, or the widget stays as it is.
    int col = -1;
    LONG best = LONG(std::lround((kWidgetCell + kWidgetGap) * s / 2));
    for (int c = std::max(0, w.downCol - 2); c <= w.downCol + 2; ++c) {
        if (!Fits(grid, c, w.row, size, &w))
            continue;
        RECT r = grid.CellRect(c, w.row, size);
        LONG off = std::abs(w.growLeft ? r.right - d.right : r.left - d.left);
        if (off <= best) {
            best = off;
            col = c;
        }
    }
    if (col < 0 || (size == w.size && col == w.col))
        return;
    w.size = size;
    w.col = col;
    Place(w, true, grid);
    w.surface->Invalidate();
}

void CALLBACK DesktopWidgets::OnWinEvent(HWINEVENTHOOK, DWORD, HWND h, LONG obj, LONG child, DWORD, DWORD)
{
    if (!g_widgets || obj != OBJID_WINDOW || child != CHILDID_SELF || !h || GetAncestor(h, GA_ROOT) != h)
        return;
    g_widgets->RequestRestack();
}

void DesktopWidgets::RequestRestack()
{
    if (!restackPosted_ && enabled_ && !widgets_.empty())
        restackPosted_ = PostMessageW(host_, WM_WIDGET_RESTACK, 0, 0) != FALSE;
}

void DesktopWidgets::LogRestackAnomaly(const WidgetStackPlan& plan, HWND fg, DWORD swpErr)
{
    const std::wstring fgCls = fg ? WindowClassOf(fg) : L"(none)", hostCls = plan.desktopClass.empty() ? L"(none)" : plan.desktopClass,
                       lowCls = plan.lowestClass.empty() ? L"(none)" : plan.lowestClass;
    const std::wstring sig = std::to_wstring(plan.showDesktop) + L"|" + hostCls + L"|" + lowCls + L"|" + fgCls + L"|" + std::to_wstring(swpErr);
    const ULONGLONG now = GetTickCount64();
    if (sig == lastRestackSig_ && now - lastRestackLog_ < 30000)
        return;
    lastRestackSig_ = sig;
    lastRestackLog_ = now;
    const wchar_t* kind = plan.showDesktop ? L"show-desktop" : L"swp-failed";
    Log(L"widgets: restack %s (host=%s, lowest=%s, fg=%s, err=%lu)", kind, hostCls.c_str(), lowCls.c_str(), fgCls.c_str(), swpErr);
}

void DesktopWidgets::Restack()
{
    restackPosted_ = false;
    if (!enabled_ || widgets_.empty())
        return;
    zMoving_ = true;
    MONITORINFO mi{sizeof(mi)};
    if (!monitor_ || !GetMonitorInfoW(monitor_, &mi))
        GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    std::vector<HWND> hwnds;
    for (auto& w : widgets_)
        if (w->surface)
            hwnds.push_back(w->surface->Hwnd());
    HWND fg = GetForegroundWindow();
    const WidgetStackPlan plan =
        ComputeWidgetStackPlan(CollectStackSnapshot(hwnds), mi.rcMonitor, fg ? GetAncestor(fg, GA_ROOT) : nullptr, fg && IsOurs(fg), wasShowDesktop_);
    wasShowDesktop_ = plan.showDesktop;
    DWORD swpErr = 0;
    ApplyWidgetZOrder(hwnds, plan, swpErr);
    if (plan.showDesktop || swpErr != 0)
        LogRestackAnomaly(plan, fg, swpErr);
    zMoving_ = false;
}

void DesktopWidgets::OnDisplayChanged()
{
    if (!enabled_)
        return;
    MONITORINFO mi{sizeof(mi)};
    if (!monitor_ || !GetMonitorInfoW(monitor_, &mi)) {
        monitor_ = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        Log(L"widgets: display missing; falling back to primary %p", monitor_);
    }
    PlaceAll(false);
}

LRESULT CALLBACK DesktopWidgets::HostProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    auto* self = reinterpret_cast<DesktopWidgets*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (self) {
        switch (m) {
        case WM_TIMER:
            if (w == kTickTimer)
                self->Tick();
            else if (w == kSafetyTimer)
                self->Restack();
            else if (w == kGlideTimer)
                self->Glide();
            else if (w == kSaveTimer && KillTimer(h, kSaveTimer))
                self->Save();
            else if (w == kCaretTimer)
                self->BlinkCaret();
            return 0;
        case WM_WIDGET_RESTACK:
            if (self->restackPosted_)
                self->Restack();
            return 0;
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED: self->OnDisplayChanged(); return 0;
        case WM_SETTINGCHANGE:
            if (w == SPI_SETWORKAREA)
                self->OnDisplayChanged();
            return 0;
        case WM_WIDGET_REMOVE:
            if (auto* gone = reinterpret_cast<Widget*>(l); self->Has(gone))
                self->RemoveNow(*gone);
            return 0;
        case WM_WIDGET_INVALID_LAYOUT: {
            const std::wstring text =
                Tr(L"Could not read the widget layout. The original file was kept. Check the file, then turn Desktop Widgets off and on again.");
            if (self->enabled_ && !self->layoutLoaded_)
                MessageBoxW(h, (text + L"\n\n" + LayoutPath()).c_str(), L"Atrium Plus", MB_ICONWARNING);
            return 0;
        }
        case WM_WIDGET_PHOTO: {
            auto read = TakePosted<PhotoRead>(l);
            auto* wd = static_cast<Widget*>(read->widget);
            if (!self->Has(wd) || read->gen != wd->photoGen || !wd->surface)
                return 0; // removed, or a newer photo is on its way
            WidgetContent& c = wd->content;
            if (!c.imageKey.empty())
                wd->surface->ForgetImage(c.imageKey);
            c.photo = read->path;
            c.image = read->image.Empty() ? nullptr : std::make_shared<const IconImage>(std::move(read->image));
            c.imageKey = L"photo:" + std::to_wstring(read->gen);
            wd->photoAt = GetTickCount64();
            wd->surface->Invalidate();
            return 0;
        }
        case WM_WIDGET_WEATHER:
            if (!self->weather_)
                return 0;
            self->world_.weather = self->weather_->Latest();
            for (auto& wd : self->widgets_)
                if (wd->kind == WidgetKind::Weather && wd->surface)
                    wd->surface->Invalidate();
            return 0;
        case WM_WIDGET_BLUETOOTH:
            if (!self->bluetooth_)
                return 0;
            self->world_.bluetooth = self->bluetooth_->Latest();
            self->world_.bluetoothRead = self->bluetooth_->Read();
            for (auto& wd : self->widgets_)
                if (wd->kind == WidgetKind::Bluetooth && wd->surface)
                    wd->surface->Invalidate();
            return 0;
        case WM_TIMECHANGE:
            self->world_.city = LocalCity();
            self->lastTick_ = {};
            self->Tick();
            return 0;
        default: break;
        }
    }
    return DefWindowProcW(h, m, w, l);
}

void DesktopWidgets::UpdateSources()
{
    const auto has = [&](WidgetKind kind) { return std::ranges::any_of(widgets_, [kind](const auto& w) { return w->kind == kind; }); };
    const bool weather = has(WidgetKind::Weather), bluetooth = has(WidgetKind::Bluetooth);
    if (weather && !weather_) {
        weather_ = std::make_unique<WeatherSource>(host_, WM_WIDGET_WEATHER);
        world_.weather = weather_->Latest();
    }
    if (bluetooth && !bluetooth_)
        bluetooth_ = std::make_unique<BluetoothBatteries>(host_, WM_WIDGET_BLUETOOTH);
    if (weather_)
        weather_->SetActive(weather);
    if (bluetooth_)
        bluetooth_->SetActive(bluetooth);
    watchNetwork_ = has(WidgetKind::Network);
    network_->SetActive(watchNetwork_);
    const bool system = has(WidgetKind::System), battery = has(WidgetKind::Battery);
    if (system && !watchSystem_) {
        cpuTotal_ = 0;
        SampleSystem();
    }
    watchSystem_ = system;
    if (battery && !watchBattery_ && onStatusRequest)
        onStatusRequest();
    watchBattery_ = battery;
    if (watchNetwork_ || watchSystem_ || has(WidgetKind::Clock) || has(WidgetKind::Digital) || has(WidgetKind::Calendar) || has(WidgetKind::Photos))
        SetTimer(host_, kTickTimer, 1000, nullptr);
    else
        KillTimer(host_, kTickTimer);
}

void DesktopWidgets::Tick()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    const bool day = t.wYear != lastTick_.wYear || t.wMonth != lastTick_.wMonth || t.wDay != lastTick_.wDay;
    const bool minute = day || t.wHour != lastTick_.wHour || t.wMinute != lastTick_.wMinute;
    const bool sample = watchSystem_ && (minute || t.wSecond / 2 != lastTick_.wSecond / 2);
    lastTick_ = t;
    if (sample)
        SampleSystem();
    ULONGLONG now = GetTickCount64();
    if (watchNetwork_)
        network_->Sample();
    for (auto& w : widgets_) {
        if (!w->surface)
            continue;
        if (w->kind == WidgetKind::Clock || (minute && w->kind == WidgetKind::Digital) || (day && w->kind == WidgetKind::Calendar) ||
            (sample && w->kind == WidgetKind::System) || w->kind == WidgetKind::Network)
            w->surface->Invalidate();
        if (w->kind == WidgetKind::Photos && w->photoAt && now - w->photoAt > kPhotoMs)
            LoadPhoto(*w, true);
    }
}

void DesktopWidgets::SampleSystem()
{
    auto u64 = [](FILETIME f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    FILETIME idle, kernel, user;
    if (GetSystemTimes(&idle, &kernel, &user)) {
        uint64_t i = u64(idle), total = u64(kernel) + u64(user); // kernel time includes idle time
        if (cpuTotal_ && total > cpuTotal_)
            world_.cpu = std::clamp(1.f - float(double(i - cpuIdle_) / double(total - cpuTotal_)), 0.f, 1.f);
        cpuIdle_ = i;
        cpuTotal_ = total;
    }
    MEMORYSTATUSEX ms{sizeof(ms)};
    if (GlobalMemoryStatusEx(&ms)) {
        constexpr double kGb = 1024.0 * 1024 * 1024;
        world_.memory = float(ms.dwMemoryLoad) / 100.f;
        world_.memoryTotalGb = double(ms.ullTotalPhys) / kGb;
        world_.memoryGb = double(ms.ullTotalPhys - ms.ullAvailPhys) / kGb;
    }
    wchar_t windows[MAX_PATH] = {};
    GetWindowsDirectoryW(windows, MAX_PATH);
    std::wstring root = std::wstring(windows).substr(0, 3); // "C:\"
    ULARGE_INTEGER avail{}, total{}, free{};
    if (GetDiskFreeSpaceExW(root.c_str(), &avail, &total, &free) && total.QuadPart) {
        world_.disk = 1.f - float(double(free.QuadPart) / double(total.QuadPart));
        world_.diskFreeGb = double(avail.QuadPart) / (1024.0 * 1024 * 1024);
    }
}

// ---- photos ------------------------------------------------------------------

void DesktopWidgets::PickFolder(Widget& w)
{
    winrt::com_ptr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put()))))
        return;
    FILEOPENDIALOGOPTIONS o = 0;
    dialog->GetOptions(&o);
    dialog->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(Tr(L"Choose a photo folder"));
    Widget* wp = &w;
    winrt::com_ptr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(dialog->Show(host_)) || FAILED(dialog->GetResult(item.put())) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
        return;
    if (Has(wp)) { // the dialog ran its own message loop
        wp->content.folder = path;
        Save();
        LoadPhoto(*wp, true);
        Log(L"widgets: photos from a chosen folder");
    }
    CoTaskMemFree(path);
}

// another: a different picture of the folder; else the one shown, read again (a new size).
void DesktopWidgets::LoadPhoto(Widget& w, bool another)
{
    if (!w.surface)
        return;
    float s = Grid().scale;
    UINT pw = UINT(std::lround(WidgetWidth(w.size) * s)), ph = UINT(std::lround(WidgetHeight(w.size) * s));
    unsigned gen = w.photoGen = ++photoGen_;
    w.photoAt = GetTickCount64(); // no second request while this one runs
    {
        std::lock_guard g(photoMu_);
        std::erase_if(photoJobs_, [&](const PhotoJob& j) { return j.widget == &w; });
        photoJobs_.push_back({w.content.photo, another, w.content.folder.empty() ? PicturesFolder() : w.content.folder, &w, gen, pw, ph, host_});
        if (!photoWorker_.joinable() && !photoStop_)
            photoWorker_ = std::thread([this] { PhotoWorker(); });
    }
    photoCv_.notify_one();
}

void DesktopWidgets::PhotoWorker()
{
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    std::mt19937 rng{std::random_device{}()};
    for (PhotoJob job;;) {
        {
            std::unique_lock g(photoMu_);
            photoCv_.wait(g, [this] { return photoStop_ || !photoJobs_.empty(); });
            if (photoStop_)
                break;
            job = std::move(photoJobs_.front());
            photoJobs_.pop_front();
        }
        std::wstring path = job.current;
        if (job.another || path.empty()) {
            std::vector<std::wstring> all;
            ListPhotos(job.folder, all);
            if (all.size() > 1)
                std::erase(all, job.current);
            path = all.empty() ? L"" : all[std::uniform_int_distribution<size_t>(0, all.size() - 1)(rng)];
        }
        auto img = path.empty() ? IconImage{} : ReadPhoto(path, job.pw, job.ph);
        PostOwned(job.host, WM_WIDGET_PHOTO, 0, std::make_unique<PhotoRead>(PhotoRead{job.widget, job.gen, path, std::move(img)}));
    }
    if (com)
        CoUninitialize();
}

// ---- input -------------------------------------------------------------------

LRESULT DesktopWidgets::MouseActivate(const Widget& w, LPARAM lp) const
{
    if (!Editable(w.kind) || HIWORD(lp) != WM_LBUTTONDOWN || LOWORD(lp) != HTCLIENT || !w.surface)
        return MA_NOACTIVATE;
    POINT pt{};
    if (!GetCursorPos(&pt) || GripAt(w, pt) != 0)
        return MA_NOACTIVATE;
    if (w.kind == WidgetKind::Notes)
        return MA_ACTIVATE;
    ScreenToClient(w.surface->Hwnd(), &pt);
    const D2D1_POINT_2F p = D2D1::Point2F(float(pt.x) / w.surface->Scale(), float(pt.y) / w.surface->Scale());
    for (const WidgetHit& h : w.hits)
        if (h.id != L"caret" && p.x >= h.rect.left && p.x < h.rect.right && p.y >= h.rect.top && p.y < h.rect.bottom)
            return (h.id.starts_with(L"item:") || h.id == L"add") ? MA_ACTIVATE : MA_NOACTIVATE;
    return MA_NOACTIVATE;
}

bool DesktopWidgets::UpdateCursor(const Widget& w, LPARAM lp, LRESULT& r) const
{
    POINT p;
    GetCursorPos(&p);
    int grip = w.resizing ? (w.growLeft ? -1 : 1) : w.down ? 0 : GripAt(w, p);
    if (LOWORD(lp) != HTCLIENT || !grip)
        return false;
    SetCursor(LoadCursorW(nullptr, grip < 0 ? IDC_SIZENESW : IDC_SIZENWSE));
    r = TRUE;
    return true;
}

bool DesktopWidgets::Message(Widget& w, UINT m, WPARAM wp, LPARAM lp, LRESULT& r)
{
    switch (m) {
    case WM_MOUSEACTIVATE: r = MouseActivate(w, lp); return true;
    case WM_WINDOWPOSCHANGING: {
        // Activation still gives editable widgets keyboard focus, without changing their layer.
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        if (!zMoving_) {
            if (!(pos->flags & SWP_NOZORDER))
                RequestRestack();
            pos->flags |= SWP_NOZORDER;
        }
        return false;
    }
    case WM_MOUSEWHEEL:
        if (w.kind != WidgetKind::Reminders)
            return false;
        w.content.scroll =
            std::clamp(w.content.scroll - float(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA * kReminderRow * 3, 0.f, ReminderScrollMax(w.content, w.size));
        w.surface->Invalidate();
        return true;
    case WM_SETCURSOR: return UpdateCursor(w, lp, r);
    case WM_MOUSELEAVE:
        w.tracking = false;
        if (w.hover && !w.down) {
            w.hover = false;
            w.surface->Invalidate();
        }
        return true;
    case WM_LBUTTONDOWN: {
        w.down = true;
        w.dragging = false;
        GetCursorPos(&w.downAt);
        w.downRect = w.surface->Rect();
        int grip = GripAt(w, w.downAt);
        w.growLeft = grip < 0;
        w.resizing = grip != 0;
        w.downSize = w.size;
        w.downCol = w.col;
        if (w.resizing) {
            EndEdit(w);
            w.surface->ReserveResize(D2D1::SizeF(WidgetWidth(WidgetSupports(w.kind, WidgetSize::Medium) ? WidgetSize::Medium : WidgetSize::Small),
                                                 WidgetHeight(WidgetSupports(w.kind, WidgetSize::Large) ? WidgetSize::Large : WidgetSize::Small)));
        }
        SetCapture(w.surface->Hwnd());
        return true;
    }
    case WM_MOUSEMOVE: {
        if (!w.tracking) {
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, w.surface->Hwnd(), 0};
            w.tracking = TrackMouseEvent(&t) != FALSE;
        }
        if (!w.hover) {
            w.hover = true;
            w.surface->Invalidate();
        }
        if (!w.down)
            return true;
        POINT p;
        GetCursorPos(&p);
        if (w.resizing) {
            DragSize(w, p);
            return true;
        }
        int dx = p.x - w.downAt.x, dy = p.y - w.downAt.y;
        if (!w.dragging && std::abs(dx) + std::abs(dy) > int(6 * w.surface->Scale())) {
            w.dragging = true;
            w.glideMs = 0;
            EndEdit(w);
            Restack(); // dragging stays on the desktop, below open application windows
        }
        if (w.dragging)
            w.surface->Move(RECT{w.downRect.left + dx, w.downRect.top + dy, w.downRect.right + dx, w.downRect.bottom + dy});
        return true;
    }
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED: {
        if (!w.down)
            return m == WM_LBUTTONUP;
        w.down = false;
        bool dragged = w.dragging, resized = w.resizing;
        w.dragging = w.resizing = false;
        if (m == WM_LBUTTONUP && GetCapture() == w.surface->Hwnd())
            ReleaseCapture();
        POINT at;
        GetCursorPos(&at);
        if (RECT now = w.surface->Rect(); w.hover && !PtInRect(&now, at)) {
            w.hover = false; // let go outside it (its WM_MOUSELEAVE came while it was held)
            w.surface->Invalidate();
        }
        if (resized) {
            if (w.glideMs <= 0)
                w.surface->ReserveResize(D2D1::SizeF());
            if (w.size != w.downSize) {
                if (w.kind == WidgetKind::Photos)
                    LoadPhoto(w, false); // the same photo, cropped for the new size
                Save();
                Log(L"widgets: %s resized to %s at %d,%d", NameOf(w.kind), SizeName(w.size), w.col, w.row);
            }
        } else if (dragged) {
            // Snaps to the nearest free place of the grid and glides there.
            const auto grid = Grid();
            const auto drop = grid.DropCell(w.surface->Rect(), w.size);
            int c = w.col, rr = w.row;
            if (FreeCellNear(grid, drop.x, drop.y, w.size, &w, c, rr)) {
                w.col = c;
                w.row = rr;
            }
            Place(w, true, grid);
            Save();
            Restack();
            Log(L"widgets: %s moved to %d,%d", NameOf(w.kind), w.col, w.row);
        } else if (m == WM_LBUTTONUP) {
            if (Editable(w.kind))
                Click(w, POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
            else
                Activate(w);
        }
        return true;
    }
    case WM_RBUTTONUP: Menu(w); return true;
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: return true;
    case WM_CHAR:
    case WM_KEYDOWN: return w.content.editing && Key(w, m, wp);
    case WM_KILLFOCUS: EndEdit(w); return false;
    case WM_IME_STARTCOMPOSITION: PlaceImeWindow(w); return false; // the input method's own window
    default: return false;
    }
}

void DesktopWidgets::Activate(Widget& w)
{
    POINT p;
    GetCursorPos(&p);
    POINT c = w.surface->ScreenToContent(p);
    float s = w.surface->Scale();
    w.surface->Ripple(float(c.x) / s, float(c.y) / s);
    std::wstring open;
    switch (w.kind) {
    case WidgetKind::Clock:
    case WidgetKind::Digital: open = L"ms-clock:"; break;
    case WidgetKind::Calendar:
        if (onCalendar)
            onCalendar();
        break;
    case WidgetKind::System: open = L"taskmgr.exe"; break;
    case WidgetKind::Battery: open = world_.status.battery ? L"ms-settings:batterysaver" : L"ms-settings:powersleep"; break;
    case WidgetKind::Bluetooth: open = L"ms-settings:bluetooth"; break; // Bluetooth & devices: each device with its battery
    case WidgetKind::Network: open = L"ms-settings:network-status"; break; // 网络和 Internet: the adapters, their speeds and their usage
    case WidgetKind::Photos:
        if (w.content.photo.empty())
            PickFolder(w);
        else
            open = w.content.photo;
        break;
    case WidgetKind::Weather:
        // Windows' weather app, else its web page.
        if (INT_PTR(ShellExecuteW(nullptr, L"open", L"msnweather:", nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
            open = L"https://www.msn.cn/zh-cn/weather/forecast";
        break;
    default: break;
    }
    if (!open.empty())
        ShellExecuteW(nullptr, L"open", open.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    Log(L"widgets: %s opened", NameOf(w.kind));
}

void DesktopWidgets::Click(Widget& w, POINT content)
{
    if (w.kind == WidgetKind::Notes) {
        StartEdit(w, -1);
        return;
    }
    float s = w.surface->Scale();
    D2D1_POINT_2F p = D2D1::Point2F(float(content.x) / s, float(content.y) / s);
    std::wstring id;
    for (const WidgetHit& h : w.hits)
        if (h.id != L"caret" && p.x >= h.rect.left && p.x < h.rect.right && p.y >= h.rect.top && p.y < h.rect.bottom) {
            id = h.id;
            break;
        }
    WidgetContent& c = w.content;
    if (id.starts_with(L"toggle:")) {
        size_t i = size_t(_wtoi(id.c_str() + 7));
        if (c.editing && c.item == int(i))
            EndEdit(w);
        if (i < c.items.size() && !c.items[i].text.empty()) {
            c.items[i].done = !c.items[i].done;
            SaveSoon();
        }
        w.surface->Invalidate();
    } else if (id.starts_with(L"item:")) {
        StartEdit(w, _wtoi(id.c_str() + 5));
    } else if (id == L"add") {
        EndEdit(w);
        c.items.push_back({});
        StartEdit(w, int(c.items.size()) - 1);
    } else {
        EndEdit(w);
    }
}

void DesktopWidgets::BlinkCaret()
{
    bool any = false;
    for (auto& w : widgets_)
        if (w->content.editing) {
            w->content.caretOn = !w->content.caretOn;
            w->surface->Invalidate();
            any = true;
        }
    if (!any)
        KillTimer(host_, kCaretTimer);
}

void DesktopWidgets::StartEdit(Widget& w, int item)
{
    WidgetContent& c = w.content;
    if (c.editing && c.item != item) {
        // Another reminder: an empty one being left goes, which may move this one up.
        if (w.kind == WidgetKind::Reminders && c.item >= 0 && c.item < item && c.items[size_t(c.item)].text.empty())
            --item;
        EndEdit(w);
    }
    if (w.kind == WidgetKind::Reminders && (item < 0 || item >= int(c.items.size())))
        return;
    c.editing = true;
    c.item = item;
    c.caret = w.kind == WidgetKind::Notes ? c.text.size() : c.items[size_t(item)].text.size();
    c.caretOn = true;
    if (w.kind == WidgetKind::Reminders) {
        float view = WidgetHeight(w.size) - kReminderTop - kReminderBottom;
        float top = float(item) * kReminderRow;
        c.scroll = std::clamp(c.scroll, std::max(0.f, top + kReminderRow - view), top);
    }
    SetTimer(host_, kCaretTimer, kCaretMs, nullptr);
    if (GetForegroundWindow() != w.surface->Hwnd())
        SetForegroundWindow(w.surface->Hwnd());
    SetFocus(w.surface->Hwnd());
    w.surface->Invalidate();
}

void DesktopWidgets::EndEdit(Widget& w)
{
    WidgetContent& c = w.content;
    if (!c.editing)
        return;
    c.editing = false;
    if (w.kind == WidgetKind::Reminders && c.item >= 0 && c.item < int(c.items.size()) && c.items[size_t(c.item)].text.empty())
        c.items.erase(c.items.begin() + c.item); // nothing was typed
    c.item = -1;
    KillTimer(host_, kSaveTimer);
    Save();
    if (w.surface)
        w.surface->Invalidate();
    RequestRestack();
}

void DesktopWidgets::Insert(Widget& w, const std::wstring& s)
{
    WidgetContent& c = w.content;
    std::wstring& text = w.kind == WidgetKind::Notes ? c.text : c.items[size_t(c.item)].text;
    const size_t limit = w.kind == WidgetKind::Notes ? kMaxNoteText : kMaxReminderText;
    std::wstring add = s;
    if (w.kind == WidgetKind::Reminders) // one line
        std::ranges::replace_if(add, [](wchar_t ch) { return ch == L'\r' || ch == L'\n'; }, L' ');
    else
        std::erase(add, L'\r');
    add = ClampText(std::move(add), text.size() < limit ? limit - text.size() : 0);
    c.caret = std::min(c.caret, text.size());
    text.insert(c.caret, add);
    c.caret += add.size();
}

bool DesktopWidgets::Key(Widget& w, UINT m, WPARAM wp)
{
    WidgetContent& c = w.content;
    if (w.kind == WidgetKind::Reminders && (c.item < 0 || c.item >= int(c.items.size())))
        return false;
    std::wstring& text = w.kind == WidgetKind::Notes ? c.text : c.items[size_t(c.item)].text;
    size_t& at = c.caret;
    at = std::min(at, text.size());
    auto back = [&](size_t i) -> size_t { return i >= 2 && IS_LOW_SURROGATE(text[i - 1]) && IS_HIGH_SURROGATE(text[i - 2]) ? i - 2 : i ? i - 1 : 0; };
    auto ahead = [&](size_t i) -> size_t {
        return i + 1 < text.size() && IS_HIGH_SURROGATE(text[i]) && IS_LOW_SURROGATE(text[i + 1]) ? i + 2 : std::min(i + 1, text.size());
    };
    bool changed = false;
    if (m == WM_KEYDOWN) {
        switch (wp) {
        case VK_LEFT: at = back(at); break;
        case VK_RIGHT: at = ahead(at); break;
        case VK_HOME: {
            size_t nl = at ? text.rfind(L'\n', at - 1) : std::wstring::npos;
            at = nl == std::wstring::npos ? 0 : nl + 1;
            break;
        }
        case VK_END: {
            size_t nl = text.find(L'\n', at);
            at = nl == std::wstring::npos ? text.size() : nl;
            break;
        }
        case VK_DELETE:
            if (at < text.size()) {
                text.erase(at, ahead(at) - at);
                changed = true;
            }
            break;
        default: return false; // WM_CHAR follows for the rest
        }
    } else {
        wchar_t ch = wchar_t(wp);
        if (ch == 27) { // Esc
            EndEdit(w);
            return true;
        }
        if (ch == L'\r') {
            if (w.kind == WidgetKind::Notes) {
                Insert(w, L"\n");
                changed = true;
            } else if (text.empty()) {
                EndEdit(w);
                return true;
            } else { // the next reminder, right below
                int next = c.item + 1;
                c.items.insert(c.items.begin() + next, Reminder{});
                c.editing = false; // the one typed stays as it is
                SaveSoon();
                StartEdit(w, next);
                return true;
            }
        } else if (ch == 8) { // Backspace
            if (at) {
                size_t from = back(at);
                text.erase(from, at - from);
                at = from;
                changed = true;
            }
        } else if (ch == 22) { // Ctrl+V
            if (OpenClipboard(w.surface->Hwnd())) {
                if (HANDLE data = GetClipboardData(CF_UNICODETEXT))
                    if (const auto* p = static_cast<const wchar_t*>(GlobalLock(data))) {
                        Insert(w, p);
                        GlobalUnlock(data);
                        changed = true;
                    }
                CloseClipboard();
            }
        } else if (ch >= 0x20 || ch == L'\t') {
            Insert(w, std::wstring(1, ch));
            changed = true;
        } else {
            return true; // other control keys
        }
    }
    if (changed)
        SaveSoon();
    c.caretOn = true;
    SetTimer(host_, kCaretTimer, kCaretMs, nullptr); // the caret stays lit while typing
    w.surface->Invalidate();
    return true;
}

// The input method's composition and candidates next to the caret.
void DesktopWidgets::PlaceImeWindow(Widget& w)
{
    auto caret = std::ranges::find_if(w.hits, [](const WidgetHit& h) { return h.id == L"caret"; });
    if (caret == w.hits.end() || !w.surface)
        return;
    float s = w.surface->Scale();
    POINT p = w.surface->ContentToScreen(POINT{LONG(caret->rect.left * s), LONG(caret->rect.top * s)});
    ScreenToClient(w.surface->Hwnd(), &p);
    HIMC imc = ImmGetContext(w.surface->Hwnd());
    if (!imc)
        return;
    COMPOSITIONFORM cf{CFS_POINT, p, {}};
    ImmSetCompositionWindow(imc, &cf);
    CANDIDATEFORM cand{0, CFS_CANDIDATEPOS, POINT{p.x, p.y + LONG((caret->rect.bottom - caret->rect.top) * s) + 4}, {}};
    ImmSetCandidateWindow(imc, &cand);
    ImmReleaseContext(w.surface->Hwnd(), imc);
}

// A world clock's cities: which one to change, then the city in its place (both in menus at `at`).
void DesktopWidgets::PickCity(Widget& w, POINT at)
{
    if (!menu)
        return;
    const std::vector<std::wstring> cities = WidgetCities(w.kind, w.content.cities);
    std::vector<MenuEntry> slots{{Tr(L"Change which city"), 0, false, false, true}};
    for (size_t i = 0; i < cities.size(); ++i)
        slots.push_back({Tr(cities[i].c_str()), int(i) + 1});
    Widget* target = &w;
    menu->Open(std::move(slots), at, MenuPlace::Below, [this, target, at](int slot) {
        if (slot <= 0 || !Has(target))
            return;
        const auto cities = WidgetCities(target->kind, target->content.cities);
        std::vector<MenuEntry> list{{TrFormat(L"Change “%s” to", Tr(cities[size_t(slot - 1)].c_str())), 0, false, false, true}};
        const auto& all = WorldCities();
        for (size_t i = 0; i < all.size(); ++i)
            list.push_back({Tr(all[i].name), int(i) + 1, cities[size_t(slot - 1)] == all[i].name});
        menu->Open(std::move(list), at, MenuPlace::Below, [this, target, slot, cities](int pick) {
            if (pick <= 0 || !Has(target))
                return;
            Widget& w = *target;
            std::vector<std::wstring> chosen = cities;
            if (chosen.size() < w.content.cities.size())
                chosen.insert(chosen.end(), w.content.cities.begin() + chosen.size(), w.content.cities.end());
            chosen[size_t(slot - 1)] = WorldCities()[size_t(pick - 1)].name;
            w.content.cities = std::move(chosen);
            Save();
            w.surface->Invalidate();
            Log(L"widgets: a world clock shows %s", w.content.cities[size_t(slot - 1)].c_str());
        });
    });
    if (w.kind == WidgetKind::Digital)
        menu->EnableReorder([this, target](int from, int to) {
            if (!Has(target))
                return;
            auto cities = WidgetCities(target->kind, target->content.cities);
            const int step = from < to ? 1 : -1;
            for (int i = from - 1; i != to - 1; i += step)
                std::swap(cities[i], cities[i + step]);
            auto& saved = target->content.cities;
            if (saved.size() < cities.size())
                saved.resize(cities.size());
            std::move(cities.begin(), cities.end(), saved.begin());
            Save();
            target->surface->Invalidate();
        });
}

void DesktopWidgets::Menu(Widget& w)
{
    if (!menu)
        return;
    constexpr int kSmall = 1, kMedium = 2, kLarge = 3, kRemove = 4, kFolder = 5, kNextPhoto = 6, kClearDone = 7, kAdd = 8, kCities = 9;
    constexpr int kAnalog = 10, kDigital = 11;
    std::vector<MenuEntry> entries;
    auto size = [&](int id, WidgetSize s, const wchar_t* label) { entries.push_back({label, id, w.size == s, !WidgetSupports(w.kind, s)}); };
    size(kSmall, WidgetSize::Small, Tr(L"Small"));
    size(kMedium, WidgetSize::Medium, Tr(L"Medium"));
    size(kLarge, WidgetSize::Large, Tr(L"Large"));
    entries.push_back({});
    if (w.kind == WidgetKind::Clock || w.kind == WidgetKind::Digital) {
        entries.push_back({Tr(L"Analog clock"), kAnalog, w.kind == WidgetKind::Clock});
        entries.push_back({Tr(L"Digital clock"), kDigital, w.kind == WidgetKind::Digital});
        entries.push_back({});
    }
    if (w.kind == WidgetKind::Photos) {
        entries.push_back({Tr(L"Choose a photo folder…"), kFolder});
        entries.push_back({Tr(L"Next photo"), kNextPhoto});
        entries.push_back({});
    }
    if (HasWorldClocks(w.kind, w.size)) {
        entries.push_back({Tr(L"Choose city…"), kCities});
        entries.push_back({});
    }
    if (w.kind == WidgetKind::Reminders) {
        bool anyDone = std::ranges::any_of(w.content.items, [](const Reminder& r) { return r.done; });
        entries.push_back({Tr(L"Clear completed"), kClearDone, false, !anyDone});
        entries.push_back({});
    }
    entries.push_back({Tr(L"Remove widget"), kRemove});
    entries.push_back({Tr(L"Add Widgets…"), kAdd});
    POINT p;
    GetCursorPos(&p);
    Widget* target = &w;
    menu->Open(std::move(entries), p, MenuPlace::Below, [this, target, p](int cmd) {
        if (cmd == kAdd) {
            if (onAddWidgets)
                onAddWidgets();
            return;
        }
        if (!Has(target))
            return; // gone while the menu was open
        Widget& w = *target;
        switch (cmd) {
        case kSmall:
        case kMedium:
        case kLarge: Resize(w, cmd == kSmall ? WidgetSize::Small : cmd == kMedium ? WidgetSize::Medium : WidgetSize::Large); break;
        case kFolder: PickFolder(w); break;
        case kCities: PickCity(w, p); break;
        case kAnalog:
        case kDigital: {
            const auto kind = cmd == kAnalog ? WidgetKind::Clock : WidgetKind::Digital;
            if (w.kind != kind) {
                w.kind = kind;
                Save();
                w.surface->Invalidate();
            }
            break;
        }
        case kNextPhoto: LoadPhoto(w, true); break;
        case kClearDone:
            EndEdit(w);
            std::erase_if(w.content.items, [](const Reminder& r) { return r.done; });
            Save();
            w.surface->Invalidate();
            break;
        case kRemove: Remove(w); break; // w is gone
        default: break;
        }
    });
}

// ---- painting ------------------------------------------------------------------

// Without glass there is no glass shadow: a soft one of its own in the margin, a little lower
// than the face, as under macOS's widgets. Only around the face (it is opaque, and already drawn).
void DesktopWidgets::PaintShadow(Canvas& c, D2D1_RECT_F face)
{
    ID2D1DeviceContext* d2d = c.D2D();
    winrt::com_ptr<ID2D1Factory> factory;
    d2d->GetFactory(factory.put());
    winrt::com_ptr<ID2D1RectangleGeometry> outer;
    winrt::com_ptr<ID2D1RoundedRectangleGeometry> inner;
    winrt::com_ptr<ID2D1PathGeometry> ring;
    winrt::com_ptr<ID2D1GeometrySink> sink;
    const D2D1_RECT_F px = c.Px(face);
    const float r = kWidgetRadius * c.scale, room = 14 * c.scale;
    if (FAILED(factory->CreateRectangleGeometry(D2D1::RectF(px.left - room, px.top - room, px.right + room, px.bottom + room), outer.put())) ||
        FAILED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(px, r, r), inner.put())) || FAILED(factory->CreatePathGeometry(ring.put())) ||
        FAILED(ring->Open(sink.put())) || FAILED(outer->CombineWithGeometry(inner.get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.get())) ||
        FAILED(sink->Close()))
        return;
    d2d->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), ring.get()), nullptr);
    for (int i = 9; i >= 1; --i)
        c.Fill(D2D1::RectF(face.left - float(i), face.top - float(i) + 2, face.right + float(i), face.bottom + float(i) + 2), kWidgetRadius + float(i),
               D2D1::ColorF(0, 0, 0, 0.018f));
    d2d->PopLayer();
}

void DesktopWidgets::Paint(Widget& w, Canvas& c)
{
    RECT rect = w.surface->Rect();
    const float width = float(rect.right - rect.left) / c.scale, height = float(rect.bottom - rect.top) / c.scale;
    const auto bounds = D2D1::RectF(0, 0, width, height);
    // Preserve each size's layout. Only its viewport grows or shrinks, so a
    // large face is revealed without squeezing its columns into a small one.
    c.Clip(bounds);
    if (c.panel && material_ != WidgetMaterial::Color)
        c.Fill(bounds, 0, c.theme.panel);
    GetLocalTime(&world_.now);
    if (w.kind == WidgetKind::Reminders)
        w.content.scroll = std::clamp(w.content.scroll, 0.f, ReminderScrollMax(w.content, w.size));
    PaintWidget(c, w.kind, w.size, material_, w.content, world_, w.hits);
    if ((w.hover || w.resizing) && !w.dragging && Resizable(w.kind)) {
        // Both corners use the same quiet arc; either can be dragged to resize.
        const float r = kWidgetRadius, h = height;
        c.Arc(r, h - r, r - 6, 100.f, 170.f, c.theme.subtext, 3.5f);
        c.Arc(width - r, h - r, r - 6, 10.f, 80.f, c.theme.subtext, 3.5f);
    }
    c.Unclip();
    c.MaskRounded(bounds, kWidgetRadius);
    if (material_ == WidgetMaterial::Color)
        PaintShadow(c, bounds);
    if (w.content.editing)
        PlaceImeWindow(w);
}

} // namespace atrium
