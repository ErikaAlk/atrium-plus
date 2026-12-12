#include "../src/finder/finder.h"
#include "../src/finder/archive.h"
#include "../src/finder/image_cache.h"
#include "../src/menu/context_menu.h"
#include <filesystem>
#include <fstream>
#include <future>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

static bool CheckSelection(const std::vector<std::wstring>& paths) {
    ComPtr<IDataObject> object;
    if (FAILED(ctxmenu::GetUIObject(nullptr, paths, IID_PPV_ARGS(&object)))) return false;
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM medium{};
    if (FAILED(object->GetData(&format, &medium))) return false;
    const auto drop = static_cast<HDROP>(medium.hGlobal);
    const auto count = DragQueryFileW(drop, 0xffffffff, nullptr, 0);
    std::vector<std::wstring> result;
    for (UINT i = 0; i < count; ++i) {
        std::wstring path(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
        path.resize(DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size())));
        result.push_back(std::move(path));
    }
    ReleaseStgMedium(&medium);
    ComPtr<IContextMenu> menu;
    return result == paths && SUCCEEDED(ctxmenu::GetUIObject(nullptr, paths, IID_PPV_ARGS(&menu)));
}

static bool CheckCache() {
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> surface;
    ComPtr<ID2D1Factory> factory;
    ComPtr<ID2D1RenderTarget> target;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateBitmap(16, 16, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &surface)) ||
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())) ||
        FAILED(factory->CreateWicBitmapRenderTarget(surface.Get(), props, &target))) return false;
    ImageCache images;
    images.BeginFrame();
    const auto format = D2D1::BitmapProperties(target->GetPixelFormat());
    for (int index = 0; index < 26; ++index) {
        ID2D1Bitmap* bitmap = nullptr;
        if (FAILED(target->CreateBitmap({1024, 1024}, nullptr, 0, format, &bitmap))) return false;
        images.Put(std::to_wstring(index), bitmap, 1);
        if (!images.Get(L"0")) return false;
    }
    images.EndFrame();
    if (images.Get(L"1") || images.Get(L"2") || !images.Get(L"3") || !images.Get(L"25")) return false;
    images.RemoveIf([](const auto& key) { return key == L"3"; });
    return !images.Get(L"3") && images.Get(L"0");
}

static std::string Read(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

static int CheckFiles() {
    const auto root = fs::current_path() / (L"finder-test-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(root)) return 2;
    const auto base = (root / L"压缩测试").wstring();
    for (unsigned i = 1; i <= 100; ++i)
        if (finder_archive::CreateDestination(base) != finder_archive::Numbered(base, i)) return 3;
    auto first = root / L"压缩测试" / L"文件.txt";
    auto second = root / L"压缩测试 2" / L"文件.txt";
    auto third = second.parent_path() / L"-第二项.txt";
    std::ofstream(first) << "first";
    std::ofstream(second) << "second";
    std::ofstream(third) << "third";
    if (!CheckSelection({first.wstring(), second.wstring()}) || !CheckSelection({second.wstring(), third.wstring()})) return 4;

    std::ofstream(root / L"压缩测试.zip") << "existing";
    std::vector<std::wstring> paths{first.wstring(), third.wstring()};
    auto future = std::async(std::launch::async, finder_archive::Compress, paths, base);
    const auto zip2 = finder_archive::Compress(paths, base);
    const auto zip1 = future.get();
    if (zip1.empty() || zip2.empty() || zip1 == zip2 || Read(root / L"压缩测试.zip") != "existing") return 5;
    auto dest = root / L"压缩测试 100";
    if (!finder_archive::RunTar(L"-xf \"" + zip1 + L"\" -C \"" + dest.wstring() + L"\"")) return 6;
    if (Read(dest / first.filename()) != "first" || Read(dest / third.filename()) != "third") return 7;
    if (!finder_archive::Compress({(root / L"missing.txt").wstring()}, base).empty()) return 8;
    int ticks = 0;
    int hits = search::Walk(L"not-present", root.wstring(), 50, [](const auto&) { return true; }, [&] { return ++ticks >= 7; });
    if (hits != 0 || ticks != 7) return 9;
    for (const auto& path : {first, second, third, dest / first.filename(), dest / third.filename(),
                             root / L"压缩测试.zip", root / L"压缩测试 2.zip", root / L"压缩测试 3.zip"})
        if (!fs::remove(path)) return 10;
    for (unsigned i = 1; i <= 100; ++i)
        if (!fs::remove(finder_archive::Numbered(base, i))) return 11;
    if (!fs::remove(root)) return 12;
    return 0;
}

int wmain() {
    if (FAILED(OleInitialize(nullptr))) return 1;
    int result = CheckFiles();
    if (result == 0 && !CheckCache()) result = 13;
    OleUninitialize();
    std::printf("Finder check: %d\n", result);
    return result;
}
