#include "../src/finder/finder.h"
#include "../src/finder/archive.h"
#include "../src/finder/search_results.h"
#include "../src/finder/image_cache.h"
#include "../src/menu/context_menu.h"
#include <filesystem>
#include <fstream>
#include <future>
#include <random>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

static_assert(ctxmenu::CanUndoDelete(CMIC_MASK_UNICODE, S_OK));
static_assert(ctxmenu::CanUndoDelete(CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE, S_OK));
static_assert(!ctxmenu::CanUndoDelete(CMIC_MASK_UNICODE | CMIC_MASK_SHIFT_DOWN, S_OK));
static_assert(!ctxmenu::CanUndoDelete(CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE | CMIC_MASK_CONTROL_DOWN | CMIC_MASK_SHIFT_DOWN, S_OK));
static_assert(!ctxmenu::CanUndoDelete(CMIC_MASK_UNICODE, S_FALSE));
static_assert(!ctxmenu::CanUndoDelete(CMIC_MASK_UNICODE, E_FAIL));
static_assert(!ctxmenu::CanUndoDelete(CMIC_MASK_UNICODE, E_ABORT));
static_assert(!ctxmenu::CanUndoDelete(CMIC_MASK_UNICODE, __HRESULT_FROM_WIN32(ERROR_CANCELLED)));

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
        if (!index && !images.Get(L"0")) return false;
    }
    images.EndFrame();
    // 首张位图在队尾，且本帧已使用。保留它和最新的 23 张，合计 96 MiB。
    for (int i = 0; i < 26; ++i)
        if ((images.Get(std::to_wstring(i)) != nullptr) != (i != 1 && i != 2)) return false;
    if (images.Get(L"新图")) return false;
    ID2D1Bitmap* fresh = nullptr;
    if (FAILED(target->CreateBitmap({1024, 1024}, nullptr, 0, format, &fresh))) return false;
    images.Put(L"新图", fresh, 1);
    images.BeginFrame();
    if (!images.Get(L"新图")) return false;
    images.EndFrame();
    if (images.Get(L"0")) return false;
    images.RemoveIf([](const auto& key) { return key == L"3"; });
    return !images.Get(L"3") && images.Get(L"新图");
}

static std::string Read(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

static bool CheckLockedDirectory(const fs::path& root) {
    fs::path folder, file;
    HANDLE lock;
    finder_archive::CleanupIssue issue;
    {
        finder_archive::Staging staging(root, &issue);
        folder = staging.Path();
        if (folder.empty() || MoveFileExW(folder.c_str(), (root / L"移走").c_str(), 0)) return false;
        file = folder / L"归档.zip";
        std::ofstream(file) << "locked";
        lock = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (lock == INVALID_HANDLE_VALUE) return false;
    }
    CloseHandle(lock);
    std::printf("Locked directory removal: %lu\n", issue.error);
    return issue.error == ERROR_SHARING_VIOLATION && issue.folder == folder && Read(file) == "locked" && fs::remove(file) && fs::remove(folder);
}

static bool CheckCancelledCopy(const fs::path& root) {
    const auto source = root / L"复制源";
    if (!fs::create_directory(source)) return false;
    for (int i = 0; i < 128; ++i) std::ofstream(source / std::to_wstring(i)) << "source";
    finder_archive::CleanupIssue issue;
    fs::path staged;
    std::error_code ec;
    HANDLE removed;
    {
        finder_archive::Staging staging(root, &issue);
        staged = staging.Path();
        if (staged.empty()) return false;
        const auto target = staged / source.filename();
        std::stop_source stop;
        auto copying = std::async(std::launch::async, [&] { return finder_archive::CopySource(source, target, stop.get_token()); });
        while (!fs::exists(target, ec) && !ec && copying.wait_for(std::chrono::seconds(0)) != std::future_status::ready) std::this_thread::yield();
        stop.request_stop();
        if (copying.get() || ec || !fs::is_directory(target, ec)) return false;
        // Windows 接受删除申请后，直到最后一个共享句柄关闭，目录仍可能处于待删除状态。
        removed = FindFirstChangeNotificationW(root.c_str(), FALSE, FILE_NOTIFY_CHANGE_DIR_NAME);
        if (removed == INVALID_HANDLE_VALUE) return false;
    }
    const DWORD changed = WaitForSingleObject(removed, 5000);
    FindCloseChangeNotification(removed);
    if (issue.error || changed != WAIT_OBJECT_0 || fs::exists(staged, ec) || ec) return false;
    for (int i = 0; i < 128; ++i) if (Read(source / std::to_wstring(i)) != "source") return false;
    return fs::remove_all(source, ec) == 129 && !ec;
}

static bool CheckPublishWhileOpen(const fs::path& root) {
    const auto folder = root / L"新解压";
    const auto dest = root / L"完成解压";
    if (!fs::create_directory(folder)) return false;
    auto file = folder / L"并发读取.txt";
    std::ofstream(file) << "concurrent";
    HANDLE read = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (read == INVALID_HANDLE_VALUE) return false;
    const BOOL moved = MoveFileExW(folder.c_str(), dest.c_str(), 0);
    const DWORD error = moved ? ERROR_SUCCESS : GetLastError();
    std::fprintf(stderr, "Directory move while child is open: %lu\n", error);
    if (moved || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION)) {
        CloseHandle(read);
        return false;
    }
    std::stop_source stop;
    auto cancelled = std::async(std::launch::async, [&] { return finder_archive::Publish(folder, dest.native(), L"", stop.get_token()); });
    const auto waiting = cancelled.wait_for(std::chrono::milliseconds(40));
    stop.request_stop();
    if (waiting != std::future_status::timeout || !cancelled.get().empty() || fs::exists(dest)) {
        CloseHandle(read);
        return false;
    }
    auto published = std::async(std::launch::async, [&] { return finder_archive::Publish(folder, dest.native(), L""); });
    const auto status = published.wait_for(std::chrono::milliseconds(40));
    CloseHandle(read);
    if (published.get() != dest.native() || status != std::future_status::timeout) return false;
    const auto output = dest / file.filename();
    return Read(output) == "concurrent" && fs::remove(output) && fs::remove(dest);
}

static bool CheckDamagedArchive(const fs::path& root, const fs::path& first) {
    auto large = root / L"截断内容.bin";
    std::mt19937 bytes(1729);
    {
        std::ofstream stream(large, std::ios::binary);
        for (int i = 0; i < 65536; ++i) stream.put(static_cast<char>(bytes()));
    }
    auto archive = finder_archive::Compress({first.native(), large.native()}, (root / L"中断").native());
    if (archive.empty()) return false;
    fs::resize_file(archive, fs::file_size(archive) / 2);
    auto prior = root / L"中断";
    if (!fs::create_directory(prior)) return false;
    std::ofstream(prior / L"保留.txt") << "original";
    auto direct = root / L"直接解压";
    if (!fs::create_directory(direct)) return false;
    if (finder_archive::RunTar(L"-xf \"" + archive + L"\" -C \"" + direct.native() + L"\"") ||
        Read(direct / first.filename()) != "first") return false;
    if (!finder_archive::Extract(archive).empty() || fs::exists(root / L"中断 2") ||
        Read(prior / L"保留.txt") != "original") return false;
    for (const auto& entry : fs::directory_iterator(root))
        if (entry.path().filename().native().starts_with(L".Atrium-")) return false;
    fs::remove_all(direct);
    return fs::remove(prior / L"保留.txt") && fs::remove(prior) && fs::remove(large) && fs::remove(archive);
}

static bool CheckOtherVolume(const fs::path& root, const fs::path& other) {
    if (other.root_name() == root.root_name() || !fs::is_regular_file(other)) return false;
    auto local = root / other.filename();
    if (!fs::copy_file(other, local)) return false;
    const auto content = Read(local);
    const auto plain = root / L"来源 1";
    std::ofstream(plain) << "unique";
    auto zip = finder_archive::Compress({other.native(), local.native(), plain.native()}, (root / L"跨盘").native());
    if (zip.empty() || content.empty()) return false;
    const fs::path dest = finder_archive::Extract(zip);
    if (dest.empty()) return false;
    for (auto label : {L"来源 2", L"来源 3"}) {
        auto file = dest / label / other.filename();
        if (Read(file) != content || !fs::remove(file) || !fs::remove(file.parent_path())) return false;
    }
    if (Read(dest / plain.filename()) != "unique" || !fs::remove(dest / plain.filename())) return false;
    return fs::remove(dest) && fs::remove(zip) && fs::remove(local) && fs::remove(plain);
}

static bool CheckSearchChanges(const fs::path& root) {
    const auto home = root / L"搜索";
    const auto first = home / L"甲" / L"条目.txt";
    const auto second = home / L"乙" / L"条目.txt";
    if (!fs::create_directories(first.parent_path()) || !fs::create_directory(second.parent_path())) return false;
    std::ofstream(first) << "first";
    std::ofstream(second) << "second";
    const std::vector<std::wstring> selected{first.native(), second.native(), (home / L"已移除.txt").native()};
    search::Selection before(selected, true);
    const auto moved = root / L"保留原文件.txt";
    if (!MoveFileExW(first.c_str(), moved.c_str(), 0) || !search::Missing(first.native()) || !before.Unchanged(second.native())) return false;
    auto changes = before.AfterDelete(selected);
    if (changes.removed != std::vector<std::wstring>{first.native()} || changes.retained != search::Paths{second.native()}) return false;
    const auto third = home / L"新条目.txt";
    std::ofstream(third) << "third";
    std::vector<std::wstring> hits;
    auto record = [&](const std::wstring& p) {
        if (!fs::is_regular_file(p)) return false;
        hits.push_back(p);
        return true;
    };
    search::Results results(2, record);
    if (!results.Submit(first.native()) || results.Count() || !results.NeedWalk(home.native(), false)) return false;
    if (!results.Submit(second.native()) || !results.Submit(second.native()) || results.Count() != 1) return false;
    if (results.NeedWalk(home.native(), false) || !results.NeedWalk(home.native(), true) || results.NeedWalk({}, true)) return false;
    search::Walk(L"条目", home.native(), results, [] { return false; });
    if (!results.Full() || hits != std::vector<std::wstring>{second.native(), third.native()}) return false;
    std::ofstream(first) << "replacement";
    if (before.Unchanged(first.native()) || !before.Unchanged(second.native()) || search::Missing(first.native())) return false;
    changes = before.AfterDelete(selected);
    if (!changes.removed.empty() || changes.retained != search::Paths{second.native()}) return false;
    if (!fs::remove(first) || !MoveFileExW(moved.c_str(), first.c_str(), 0) || !before.Unchanged(first.native())) return false;
    hits.clear();
    search::Results restored(3, record, {second.native()});
    if (!restored.Submit(first.native())) return false;
    search::Walk(L"条目", home.native(), restored, [] { return false; });
    if (!restored.Full() || hits != std::vector<std::wstring>{first.native(), third.native()}) return false;
    if (search::ExistingAncestor(first.parent_path()) != first.parent_path().native()) return false;
    if (fs::remove_all(home) != 6) return false;
    return search::ExistingAncestor(first.parent_path()) == root.native();
}

static int CheckFiles(const fs::path& other) {
    const auto root = fs::current_path() / (L"finder-test-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(root)) return 2;
    if (!CheckLockedDirectory(root)) return 23;
    if (!CheckPublishWhileOpen(root)) return 26;
    if (!CheckCancelledCopy(root)) return 24;
    if (!CheckSearchChanges(root)) return 25;
    const auto base = (root / L"压缩测试").wstring();
    for (unsigned i = 1; i <= 100; ++i)
        if (!fs::create_directory(finder_archive::Numbered(base, i))) return 3;
    auto first = root / L"压缩测试" / L"文件.txt";
    auto second = root / L"压缩测试 2" / L"文件.txt";
    auto third = second.parent_path() / L"-第二项.txt";
    std::ofstream(first) << "first";
    std::ofstream(second) << "second";
    std::ofstream(third) << "third";
    if (!CheckSelection({first.wstring(), second.wstring()}) || !CheckSelection({second.wstring(), third.wstring()})) return 4;

    std::ofstream(root / L"压缩测试.zip") << "existing";
    std::vector<std::wstring> paths{first.wstring(), second.wstring(), third.wstring()};
    std::vector<std::wstring> results;
    search::Results matches(50, [&](const auto& hit) { results.push_back(hit); return true; });
    search::Walk(L"文件", root.native(), matches, [] { return false; });
    if (results.size() != 2) return 20;
    const auto pressed = results.front();
    std::ranges::reverse(results);
    if (finder_selection::IndexOf(results, pressed) != 1) return 21;
    results.pop_back();
    if (finder_selection::IndexOf(results, pressed) != -1) return 22;
    auto future = std::async(std::launch::async, [&] { return finder_archive::Compress(paths, base); });
    const auto zip2 = finder_archive::Compress(paths, base);
    const auto zip1 = future.get();
    if (zip1.empty() || zip2.empty() || zip1 == zip2 || Read(root / L"压缩测试.zip") != "existing") return 5;
    finder_archive::CleanupIssue cleanup;
    auto dest = fs::path(finder_archive::Extract(zip1, &cleanup));
    if (cleanup.error || dest != fs::path(zip1).replace_extension().wstring() + L" 2") {
        std::fprintf(stderr, "Extracted: %d, cleanup: %lu, publish: %lu\n", int(!dest.empty()), cleanup.error, cleanup.publishError);
        return 6;
    }
    const auto out1 = dest / first.lexically_relative(root);
    const auto out2 = dest / second.lexically_relative(root);
    const auto out3 = dest / third.lexically_relative(root);
    if (Read(out1) != "first" || Read(out2) != "second" || Read(out3) != "third") return 7;
    if (!finder_archive::Compress({(root / L"missing.txt").wstring()}, base).empty()) return 8;
    const auto parent = first.parent_path().native();
    if (finder_selection::CanRenameTogether({parent, first.native()}) ||
        finder_selection::CanRenameTogether({first.native(), parent}) ||
        !finder_selection::CanRenameTogether(paths)) return 14;
    const auto nested = finder_archive::Compress({first.native(), parent, first.native()}, L"归档");
    if (nested != base + L" 4.zip") return 15;
    auto unpack = std::async(std::launch::async, [&] { return finder_archive::Extract(nested); });
    const fs::path a = finder_archive::Extract(nested);
    const fs::path b = unpack.get();
    if (a.empty() || b.empty() || a == b) return 16;
    for (const auto& folder : {a, b}) {
        auto file = folder / first.lexically_relative(root);
        if (Read(file) != "first" || !fs::remove(file) || !fs::remove(file.parent_path()) || !fs::remove(folder)) return 17;
    }
    if (!fs::remove(nested) || !CheckDamagedArchive(root, first)) return 18;
    if (!other.empty() && !CheckOtherVolume(root, other)) return 19;
    int ticks = 0;
    search::Results missing(50, [](const auto& path) { return fs::exists(path); });
    search::Walk(L"not-present", root.wstring(), missing, [&] { return ++ticks >= 7; });
    if (missing.Count() != 0 || ticks != 7) return 9;
    for (const auto& path : {first, second, third, out1, out2, out3, out1.parent_path(), out2.parent_path(), dest,
                             root / L"压缩测试.zip", root / L"压缩测试 2.zip", root / L"压缩测试 3.zip"})
        if (!fs::remove(path)) return 10;
    for (unsigned i = 1; i <= 100; ++i)
        if (!fs::remove(finder_archive::Numbered(base, i))) return 11;
    if (!fs::remove(root)) return 12;
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (FAILED(OleInitialize(nullptr))) return 1;
    int result = CheckFiles(argc > 1 ? argv[1] : L"");
    if (result == 0 && !CheckCache()) result = 13;
    OleUninitialize();
    std::printf("Finder check: %d\n", result);
    return result;
}
