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
        if (!staging.Create(file, false)) return false;
        std::ofstream(file) << "locked";
        if (staging.FinishWriting(file)) return false;
        lock = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (lock == INVALID_HANDLE_VALUE) return false;
    }
    CloseHandle(lock);
    std::printf("Locked directory removal: %lu\n", issue.error);
    return issue.error == ERROR_SHARING_VIOLATION && issue.folder == folder && Read(file) == "locked" && fs::remove(file) && fs::remove(folder);
}

static bool CheckReplacedContent(const fs::path& root) {
    const auto moved = root / L"移走的结果";
    const auto dest = root / L"发布目录";
    finder_archive::CleanupIssue issue;
    fs::path content;
    {
        finder_archive::Staging staging(root, &issue);
        if (staging.Path().empty()) return false;
        content = staging.Path() / L"content";
        if (!staging.Create(content, true)) return false;
        const auto file = content / L"原内容.txt";
        std::ofstream(file) << "staged";
        if (staging.FinishWriting(content)) return false;
        // 另一个真实的改名操作先获得删除权限，阻止发布线程抢先改名。
        HANDLE rename = CreateFileW(content.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (rename == INVALID_HANDLE_VALUE) return false;
        auto publishing = std::async(std::launch::async, [&] { return staging.Publish(content, dest.native(), L""); });
        const auto waiting = publishing.wait_for(std::chrono::milliseconds(50));
        const DWORD size = sizeof(FILE_RENAME_INFO) + static_cast<DWORD>(moved.native().size() * sizeof(wchar_t));
        auto data = std::make_unique<BYTE[]>(size);
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(data.get());
        info->FileNameLength = size - sizeof(FILE_RENAME_INFO);
        std::memcpy(info->FileName, moved.c_str(), info->FileNameLength);
        const BOOL renamed = SetFileInformationByHandle(rename, FileRenameInfo, info, size);
        CloseHandle(rename);
        if (waiting != std::future_status::timeout || !renamed || !fs::create_directory(content)) return false;
        std::ofstream(content / L"保留.txt") << "unrelated";
        if (!publishing.get().empty() || (issue.publishError != ERROR_FILE_INVALID && issue.publishError != ERROR_FILE_NOT_FOUND)) return false;
    }
    const auto keep = content / L"保留.txt";
    const auto original = moved / L"原内容.txt";
    std::fprintf(stderr, "Replaced content: publish %lu, cleanup %lu, preserved %d\n", issue.publishError, issue.error, int(fs::exists(keep)));
    return issue.error == ERROR_FILE_INVALID && issue.folder == content.parent_path() && !fs::exists(dest) &&
           Read(keep) == "unrelated" && Read(original) == "staged" &&
           fs::remove(keep) && fs::remove(content) && fs::remove(issue.folder) && fs::remove(original) && fs::remove(moved);
}

static bool CheckForeignEntries(const fs::path& root) {
    const auto destination = root / L"发布完成.zip";
    fs::path item;
    finder_archive::CleanupIssue issue;
    {
        finder_archive::Staging staging(root, &issue);
        item = staging.Path() / L"archive.zip";
        if (!staging.Create(item, false)) return false;
        std::ofstream(item) << "original";
        if (staging.Publish(item, destination.native(), L"") != destination.native()) return false;
        std::ofstream(item) << "replacement";
    }
    if (issue.error != ERROR_DIR_NOT_EMPTY || issue.folder != item.parent_path() || Read(item) != "replacement" || Read(destination) != "original" ||
        !fs::remove(item) || !fs::remove(issue.folder) || !fs::remove(destination)) return false;

    const auto extracted = root / L"已解压";
    {
        finder_archive::Staging staging(root, &issue);
        item = staging.Path() / L"content";
        if (!staging.Create(item, true)) return false;
        std::ofstream(item / L"原文件.txt") << "original";
        if (staging.Publish(item, extracted.native(), L"") != extracted.native() || !fs::create_directory(item)) return false;
        std::ofstream(item / L"保留.txt") << "unrelated";
    }
    if (issue.error != ERROR_DIR_NOT_EMPTY || issue.folder != item.parent_path() || Read(item / L"保留.txt") != "unrelated" ||
        Read(extracted / L"原文件.txt") != "original" || !fs::remove(item / L"保留.txt") || !fs::remove(item) || !fs::remove(issue.folder) ||
        !fs::remove(extracted / L"原文件.txt") || !fs::remove(extracted)) return false;

    const auto displaced = root / L"已移动.zip";
    {
        finder_archive::Staging staging(root, &issue);
        item = staging.Path() / L"archive.zip";
        if (!staging.Create(item, false)) return false;
        std::ofstream(item) << "cancelled";
        if (staging.FinishWriting(item) || !MoveFileExW(item.c_str(), displaced.c_str(), 0)) return false;
        std::ofstream(item) << "preserve";
        std::stop_source stop;
        stop.request_stop();
        if (!staging.Publish(item, destination.native(), L"", stop.get_token()).empty()) return false;
    }
    if (issue.error != ERROR_FILE_INVALID || issue.folder != item.parent_path() || fs::exists(destination) ||
        Read(displaced) != "cancelled" || Read(item) != "preserve" || !fs::remove(displaced) || !fs::remove(item) || !fs::remove(issue.folder)) return false;

    {
        finder_archive::Staging staging(root, &issue);
        item = staging.Path() / L"content";
        if (!staging.Create(item, true)) return false;
        std::ofstream(item / L"first.txt") << "original";
        if (staging.FinishWriting(item)) return false;
        std::ofstream(item / L"second.txt") << "added";
        if (!staging.Publish(item, destination.native(), L"").empty()) return false;
    }
    return issue.error == ERROR_FILE_INVALID && issue.publishError == ERROR_FILE_INVALID && issue.folder == item.parent_path() &&
           !fs::exists(destination) && Read(item / L"first.txt") == "original" && Read(item / L"second.txt") == "added" &&
           fs::remove(item / L"first.txt") && fs::remove(item / L"second.txt") && fs::remove(item) && fs::remove(issue.folder);
}

static bool CheckWritingProtection(const fs::path& root, bool directory) {
    finder_archive::CleanupIssue issue;
    fs::path folder;
    {
        finder_archive::Staging staging(root, &issue);
        folder = staging.Path();
        const auto item = folder / (directory ? L"content" : L"archive.zip");
        if (!staging.Create(item, directory)) return false;
        const auto file = directory ? item / L"保留.txt" : item;
        std::ofstream(file) << "writing";
        if (MoveFileExW(item.c_str(), (root / L"移走的临时项目").c_str(), 0)) return false;
        if (Read(file) != "writing") return false;
    }
    return !issue.error && !fs::exists(folder);
}

static bool CheckEditedContent(const fs::path& root, bool directory) {
    finder_archive::CleanupIssue issue;
    const auto dest = root / L"发布修改结果";
    fs::path item, file;
    {
        finder_archive::Staging staging(root, &issue);
        item = staging.Path() / (directory ? L"content" : L"archive.zip");
        if (!staging.Create(item, directory)) return false;
        if (directory && !fs::create_directory(item / L"子目录")) return false;
        file = directory ? item / L"子目录" / L"内容.txt" : item;
        std::ofstream(file) << "original";
        if (staging.FinishWriting(item)) return false;
        std::ofstream(file) << "modified";
        if (!staging.Publish(item, dest.native(), L"").empty()) return false;
    }
    if (issue.error != ERROR_FILE_INVALID || issue.publishError != ERROR_FILE_INVALID || issue.folder != item.parent_path() ||
        fs::exists(dest) || Read(file) != "modified" || !fs::remove(file)) return false;
    if (directory && (!fs::remove(file.parent_path()) || !fs::remove(item))) return false;
    return fs::remove(issue.folder);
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
        const auto sources = staged / L"sources";
        auto* copies = staging.CreateCopies(sources);
        if (!copies) return false;
        const auto target = sources / source.filename();
        std::stop_source stop;
        auto copying = std::async(std::launch::async, [&] { return copies->CopySource(source, target, stop.get_token()); });
        while (!fs::exists(target, ec) && !ec && copying.wait_for(std::chrono::seconds(0)) != std::future_status::ready) std::this_thread::yield();
        stop.request_stop();
        if (copying.get() || ec || !fs::is_directory(target, ec)) return false;
        // Windows 接受删除申请后，直到最后一个共享句柄关闭，目录仍可能处于待删除状态。
        removed = FindFirstChangeNotificationW(root.c_str(), FALSE, FILE_NOTIFY_CHANGE_DIR_NAME);
        if (removed == INVALID_HANDLE_VALUE) return false;
    }
    const DWORD changed = WaitForSingleObject(removed, 5000);
    FindCloseChangeNotification(removed);
    if (issue.error || changed != WAIT_OBJECT_0) std::fprintf(stderr, "copy cleanup %lu, observed %lu\n", issue.error, changed);
    if (issue.error || changed != WAIT_OBJECT_0 || fs::exists(staged, ec) || ec) return false;
    for (int i = 0; i < 128; ++i) if (Read(source / std::to_wstring(i)) != "source") return false;
    return fs::remove_all(source, ec) == 129 && !ec;
}

static bool CheckForeignCopy(const fs::path& root, bool replaced) {
    const auto source = root / L"复制源.txt";
    const auto displaced = root / L"移出的副本.txt";
    std::ofstream(source) << "source";
    finder_archive::CleanupIssue issue;
    fs::path sources, copied, keep;
    {
        finder_archive::Staging staging(root, &issue);
        sources = staging.Path() / L"sources";
        auto* copies = staging.CreateCopies(sources);
        if (!copies) return false;
        copied = sources / source.filename();
        if (!copies->CopySource(source, copied, {})) return false;
        if (replaced && !MoveFileExW(copied.c_str(), displaced.c_str(), 0)) return false;
        keep = replaced ? copied : sources / L"新增文件.txt";
        std::ofstream(keep) << "unrelated";
        std::stop_source stop;
        stop.request_stop();
        if (copies->CopySource(source, sources / L"取消的副本.txt", stop.get_token())) return false;
    }
    if (issue.error != DWORD(replaced ? ERROR_FILE_INVALID : ERROR_DIR_NOT_EMPTY) || issue.folder != sources.parent_path() ||
        Read(keep) != "unrelated" || Read(source) != "source") return false;
    if (replaced && (Read(displaced) != "source" || !fs::remove(displaced))) return false;
    return fs::remove(keep) && fs::remove(sources) && fs::remove(issue.folder) && fs::remove(source);
}

static bool CheckReadOnlyCopy(const fs::path& root) {
    const auto source = root / L"只读原件.txt";
    std::ofstream(source) << "read-only";
    if (!SetFileAttributesW(source.c_str(), FILE_ATTRIBUTE_READONLY)) return false;
    finder_archive::CleanupIssue issue;
    fs::path folder;
    {
        finder_archive::Staging staging(root, &issue);
        folder = staging.Path();
        const auto sources = folder / L"sources";
        auto* copies = staging.CreateCopies(sources);
        if (!copies || !copies->CopySource(source, sources / source.filename(), {})) return false;
    }
    if (issue.error) std::fprintf(stderr, "Read-only cleanup: %lu\n", issue.error);
    return !issue.error && !fs::exists(folder) && Read(source) == "read-only" && (GetFileAttributesW(source.c_str()) & FILE_ATTRIBUTE_READONLY) &&
           SetFileAttributesW(source.c_str(), FILE_ATTRIBUTE_NORMAL) && fs::remove(source);
}

static bool CheckCancelledArchive(const fs::path& root) {
    const auto source = root / L"归档原件.txt";
    const auto dest = root / L"取消.zip";
    std::ofstream(source) << "original";
    finder_archive::CleanupIssue issue;
    fs::path folder;
    {
        finder_archive::Staging staging(root, &issue);
        folder = staging.Path();
        const auto sources = folder / L"sources";
        auto* copies = staging.CreateCopies(sources);
        if (!copies || !copies->CopySource(source, sources / source.filename(), {})) return false;
        const auto archive = folder / L"archive.zip";
        if (!staging.Create(archive, false)) return false;
        if (!finder_archive::RunTar(L"-a -c --options hdrcharset=UTF-8 -f \"" + archive.native() + L"\" -C \"" + sources.native() +
                                    L"\" \"./" + source.filename().native() + L"\"")) return false;
        std::stop_source stop;
        stop.request_stop();
        if (!staging.Publish(archive, dest.native(), L"", stop.get_token()).empty()) return false;
    }
    if (issue.error) std::fprintf(stderr, "Cancelled archive cleanup: %lu\n", issue.error);
    return !issue.error && !issue.publishError && !fs::exists(folder) && !fs::exists(dest) && Read(source) == "original" && fs::remove(source);
}

static bool CheckPublishWhileOpen(const fs::path& root) {
    finder_archive::CleanupIssue issue;
    finder_archive::Staging staging(root, &issue);
    const auto folder = staging.Path() / L"新解压";
    const auto dest = root / L"完成解压";
    if (!staging.Create(folder, true)) return false;
    auto file = folder / L"并发读取.txt";
    std::ofstream(file) << "concurrent";
    HANDLE read = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (read == INVALID_HANDLE_VALUE) return false;
    std::stop_source stop;
    auto cancelled = std::async(std::launch::async, [&] { return staging.Publish(folder, dest.native(), L"", stop.get_token()); });
    const auto waiting = cancelled.wait_for(std::chrono::milliseconds(40));
    stop.request_stop();
    if (waiting != std::future_status::timeout || !cancelled.get().empty() || fs::exists(dest)) {
        CloseHandle(read);
        return false;
    }
    auto published = std::async(std::launch::async, [&] { return staging.Publish(folder, dest.native(), L""); });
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
    finder_archive::CleanupIssue issue;
    auto zip = finder_archive::Compress({other.native(), local.native(), plain.native()}, (root / L"跨盘").native(), {}, &issue);
    if (zip.empty() || content.empty() || issue.error) {
        std::fprintf(stderr, "Cross-volume archive: publish %lu, cleanup %lu\n", issue.publishError, issue.error);
        return false;
    }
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
    if (!CheckReplacedContent(root)) return 27;
    if (!CheckForeignEntries(root)) return 28;
    if (!CheckWritingProtection(root, true)) return 29;
    if (!CheckWritingProtection(root, false)) return 30;
    if (!CheckEditedContent(root, true)) return 31;
    if (!CheckEditedContent(root, false)) return 32;
    if (!CheckForeignCopy(root, false)) return 33;
    if (!CheckForeignCopy(root, true)) return 34;
    if (!CheckCancelledArchive(root)) return 35;
    if (!CheckReadOnlyCopy(root)) return 36;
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
