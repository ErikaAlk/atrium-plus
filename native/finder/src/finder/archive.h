#pragma once
#include <windows.h>
#include <objbase.h>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>
#include "selection_paths.h"

namespace finder_archive {
namespace fs = std::filesystem;

inline bool NameOccupied(DWORD error) {
    return error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS;
}

inline std::wstring Numbered(const std::wstring& base, unsigned index) {
    return index == 1 ? base : base + L" " + std::to_wstring(index);
}

struct CleanupIssue {
    fs::path folder;
    DWORD error = ERROR_SUCCESS;
    DWORD publishError = ERROR_SUCCESS;
};

inline DWORD FileIdentity(const fs::path& path, BY_HANDLE_FILE_INFORMATION& info) {
    HANDLE check = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (check == INVALID_HANDLE_VALUE) return GetLastError();
    const DWORD error = GetFileInformationByHandle(check, &info) ? ERROR_SUCCESS : GetLastError();
    CloseHandle(check);
    return error;
}

inline bool SameFile(const BY_HANDLE_FILE_INFORMATION& original, const BY_HANDLE_FILE_INFORMATION& current) {
    return !((current.dwFileAttributes ^ original.dwFileAttributes) & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
           current.dwVolumeSerialNumber == original.dwVolumeSerialNumber &&
           current.nFileIndexHigh == original.nFileIndexHigh && current.nFileIndexLow == original.nFileIndexLow;
}

inline bool SameEntry(const BY_HANDLE_FILE_INFORMATION& original, const BY_HANDLE_FILE_INFORMATION& current) {
    if (!SameFile(original, current)) return false;
    if (current.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return true;
    return current.nFileSizeHigh == original.nFileSizeHigh && current.nFileSizeLow == original.nFileSizeLow &&
           !CompareFileTime(&current.ftLastWriteTime, &original.ftLastWriteTime);
}

using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

inline DWORD LockItem(const fs::path& path, const BY_HANDLE_FILE_INFORMATION& identity, Handle& file, bool checkContents) {
    HANDLE h = CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    file.reset(h);
    BY_HANDLE_FILE_INFORMATION current{};
    if (!GetFileInformationByHandle(h, &current)) return GetLastError();
    const bool same = checkContents ? SameEntry(identity, current) : SameFile(identity, current);
    return same ? ERROR_SUCCESS : ERROR_FILE_INVALID;
}

inline DWORD MarkForRemoval(HANDLE file) {
    FILE_DISPOSITION_INFO remove{TRUE};
    for (int attempt = 0; ; ++attempt) {
        if (SetFileInformationByHandle(file, FileDispositionInfo, &remove, sizeof(remove))) return ERROR_SUCCESS;
        const DWORD error = GetLastError();
        if (error != ERROR_DIR_NOT_EMPTY || attempt >= 6) return error;
        // 即使子项删除已成功，目录仍需等待所有共享读取句柄关闭。
        std::this_thread::sleep_for(std::chrono::milliseconds(5 << attempt));
    }
}

// 跨卷复制时逐项登记。取消操作后只按原标识删除已复制的项目，保留后来出现的文件。
class StagedFiles {
    std::map<fs::path, BY_HANDLE_FILE_INFORMATION> entries;

    DWORD Record(const fs::path& path) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (const DWORD error = FileIdentity(path, info)) return error;
        return entries.emplace(path, info).second ? ERROR_SUCCESS : ERROR_FILE_INVALID;
    }
public:
    bool MakeDirectory(const fs::path& path) {
        return CreateDirectoryW(path.c_str(), nullptr) && !Record(path);
    }

    bool CopySource(const fs::path& source, const fs::path& target, std::stop_token stop);

    // 压缩前登记的副本须逐项核对。解压失败时登记 tar 留下的文件，遇到链接只处理链接本身。
    DWORD Inspect(const fs::path& path, bool verifyCopies, std::stop_token stop = {}) {
        std::error_code ec;
        size_t count = 0;
        for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
            if (stop.stop_requested()) return ERROR_CANCELLED;
            BY_HANDLE_FILE_INFORMATION info{};
            if (const DWORD error = FileIdentity(it->path(), info)) return error;
            if (verifyCopies) {
                auto found = entries.find(it->path());
                if (found == entries.end() || !SameEntry(found->second, info)) return ERROR_FILE_INVALID;
            } else {
                entries.emplace(it->path(), info);
            }
            if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) it.disable_recursion_pending();
            ++count;
        }
        if (ec) return ec.value();
        return count == entries.size() ? ERROR_SUCCESS : ERROR_FILE_INVALID;
    }

    DWORD Cleanup() const {
        // 按路径逆序，子项始终在其父目录之前删除。
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            Handle file(nullptr, CloseHandle);
            if (const DWORD error = LockItem(it->first, it->second, file, true)) return error;
            if ((it->second.dwFileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)) == FILE_ATTRIBUTE_READONLY) {
                FILE_DISPOSITION_INFO_EX remove{FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE};
                if (!SetFileInformationByHandle(file.get(), FileDispositionInfoEx, &remove, sizeof(remove))) return GetLastError();
                continue;
            }
            if (const DWORD error = MarkForRemoval(file.get())) return error;
        }
        return ERROR_SUCCESS;
    }
};

// 创建时持有原对象，写入期间禁止改名。发布和清理时按原对象核实路径，并用同一个句柄完成操作。
class StagedItem {
    Handle original{nullptr, CloseHandle};
    Handle writing{nullptr, CloseHandle};
    std::unique_ptr<void, decltype(&FindCloseChangeNotification)> changes{nullptr, FindCloseChangeNotification};
    BY_HANDLE_FILE_INFORMATION identity{};
    bool published = false;

    DWORD Lock(Handle& file) {
        writing.reset();
        if (const DWORD error = LockItem(path, identity, file, false)) return error;
        return CheckChanges();
    }
public:
    fs::path path;
    std::unique_ptr<StagedFiles> copies;

    DWORD CheckChanges() const {
        return changes && WaitForSingleObject(changes.get(), 0) != WAIT_TIMEOUT ? ERROR_FILE_INVALID : ERROR_SUCCESS;
    }

    bool Create(const fs::path& item, bool directory) {
        path = item;
        if (directory && !CreateDirectoryW(path.c_str(), nullptr)) return false;
        const DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
        // 仅查询属性的句柄不参与共享检查。读取文件或列出目录才能在写入期间阻止改名。
        const DWORD access = FILE_READ_ATTRIBUTES | (directory ? FILE_LIST_DIRECTORY : FILE_READ_DATA);
        HANDLE file = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, directory ? OPEN_EXISTING : CREATE_NEW, flags, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        writing.reset(file);
        if (!GetFileInformationByHandle(file, &identity) || (identity.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            bool(identity.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory) return false;
        HANDLE anchor = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, flags, nullptr);
        if (anchor == INVALID_HANDLE_VALUE) return false;
        original.reset(anchor);
        return true;
    }

    DWORD Observe() {
        if (published) return ERROR_FILE_INVALID;
        if (!changes) {
            const bool directory = (identity.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const auto folder = directory ? path : path.parent_path();
            DWORD filter = FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;
            if (directory) filter |= FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME;
            HANDLE notify = FindFirstChangeNotificationW(folder.c_str(), directory, filter);
            if (notify == INVALID_HANDLE_VALUE) return GetLastError();
            changes.reset(notify);
        }
        return ERROR_SUCCESS;
    }

    DWORD FinishWriting() {
        if (const DWORD error = Observe()) return error;
        writing.reset();
        return ERROR_SUCCESS;
    }

    DWORD Rename(const std::wstring& destination) {
        Handle file(nullptr, CloseHandle);
        if (const DWORD error = Lock(file)) return error;
        const DWORD bytes = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
        const DWORD size = sizeof(FILE_RENAME_INFO) + bytes;
        auto buffer = std::make_unique<BYTE[]>(size);
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.get());
        info->ReplaceIfExists = FALSE;
        info->FileNameLength = bytes;
        std::memcpy(info->FileName, destination.data(), bytes);
        if (!SetFileInformationByHandle(file.get(), FileRenameInfo, info, size)) return GetLastError();
        published = true;
        changes.reset();
        original.reset();
        return ERROR_SUCCESS;
    }

    DWORD Cleanup() {
        if (published) return ERROR_SUCCESS;
        const bool directory = (identity.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (directory && !copies)
            if (const DWORD error = Observe()) return error;
        Handle file(nullptr, CloseHandle);
        if (const DWORD error = Lock(file)) return error;
        StagedFiles extracted;
        if (directory && !copies) {
            if (const DWORD error = extracted.Inspect(path, false)) return error;
            if (const DWORD error = CheckChanges()) return error;
        }
        changes.reset();
        original.reset();
        if (const DWORD error = (copies ? *copies : extracted).Cleanup()) return error;
        return MarkForRemoval(file.get());
    }
};

// 禁止临时目录被移走。清理前再次核对路径指向的卷和文件编号，目录本身通过原句柄删除。
class Staging {
    fs::path path;
    HANDLE handle = INVALID_HANDLE_VALUE;
    CleanupIssue* issue;
    std::vector<StagedItem> items;
    void Report(DWORD error) noexcept {
        if (issue) {
            issue->folder = std::move(path);
            issue->error = error;
        }
    }
    DWORD Cleanup() {
        BY_HANDLE_FILE_INFORMATION original{}, current{};
        if (!GetFileInformationByHandle(handle, &original)) return GetLastError();
        const DWORD error = FileIdentity(path, current);
        if (error) return error;
        if ((current.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !SameFile(original, current)) return ERROR_FILE_INVALID;
        DWORD failure = ERROR_SUCCESS;
        for (auto& item : items) {
            const DWORD result = item.Cleanup();
            if (!failure) failure = result;
        }
        if (failure) return failure;
        // 未登记的内容原样保留，非空目录会返回错误并提示用户。
        return MarkForRemoval(handle);
    }
public:
    explicit Staging(const fs::path& parent, CleanupIssue* report) : issue(report) {
        if (issue) *issue = {};
        GUID id{};
        wchar_t name[40]{};
        if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, ARRAYSIZE(name))) return;
        auto candidate = parent / (std::wstring(L".Atrium-") + name);
        if (!CreateDirectoryW(candidate.c_str(), nullptr)) return;
        path = std::move(candidate);
        handle = CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            Report(GetLastError());
            path.clear();
            return;
        }
        BY_HANDLE_FILE_INFORMATION info{};
        const BOOL read = GetFileInformationByHandle(handle, &info);
        if (!read || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            Report(read ? ERROR_FILE_INVALID : GetLastError());
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
            path.clear();
        }
    }
    Staging(const Staging&) = delete;
    Staging& operator=(const Staging&) = delete;
    const fs::path& Path() const { return path; }
    bool Create(const fs::path& item, bool directory) {
        if (path.empty() || item.parent_path() != path || !item.has_filename() || item.filename() == L"." || item.filename() == L"..") return false;
        StagedItem created;
        if (!created.Create(item, directory)) return false;
        items.push_back(std::move(created));
        return true;
    }
    StagedFiles* CreateCopies(const fs::path& folder) {
        if (!Create(folder, true)) return nullptr;
        items.back().copies = std::make_unique<StagedFiles>();
        return items.back().copies.get();
    }
    DWORD FinishWriting(const fs::path& temporary) {
        auto item = std::ranges::find(items, temporary, &StagedItem::path);
        return item == items.end() ? ERROR_FILE_INVALID : item->FinishWriting();
    }
    std::wstring Publish(const fs::path& temporary, const std::wstring& base, const std::wstring& extension, std::stop_token stop = {});
    ~Staging() noexcept {
        if (handle == INVALID_HANDLE_VALUE) return;
        const DWORD error = Cleanup();
        CloseHandle(handle);
        if (error) Report(error);
    }
};

inline std::wstring Staging::Publish(const fs::path& temporary, const std::wstring& base, const std::wstring& extension, std::stop_token stop) {
    if (base.empty() || base.back() == L'\\' || base.back() == L'/') return {};
    auto fail = [&](DWORD error) {
        if (issue) issue->publishError = error;
        return std::wstring{};
    };
    if (const DWORD error = FinishWriting(temporary)) return fail(error);
    for (auto& input : items) {
        if (!input.copies) continue;
        const DWORD error = input.copies->Inspect(input.path, true, stop);
        if (error == ERROR_CANCELLED) return {};
        if (error) return fail(error);
    }
    auto item = std::ranges::find(items, temporary, &StagedItem::path);
    int retries = 0;
    for (unsigned index = 1; index != 0 && !stop.stop_requested(); ++index) {
        auto destination = Numbered(base, index) + extension;
        while (!stop.stop_requested()) {
            const DWORD error = item->Rename(destination);
            if (!error) return destination;
            if (NameOccupied(error) || GetFileAttributesW(destination.c_str()) != INVALID_FILE_ATTRIBUTES) break;
            // 子文件正在被读取时，目录改名也可能返回拒绝访问。只在目标确实空闲时等待，最多约一秒。
            if (GetLastError() != ERROR_FILE_NOT_FOUND || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION) || retries >= 8)
                return fail(error);
            std::mutex mutex;
            std::unique_lock lock(mutex);
            std::condition_variable_any wake;
            wake.wait_for(lock, stop, std::chrono::milliseconds(5 << retries++), [] { return false; });
            if (stop.stop_requested()) return {};
        }
    }
    return {};
}

inline bool RunTar(const std::wstring& arguments, std::stop_token stop = {}) {
    if (stop.stop_requested()) return false;
    wchar_t sys[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(sys, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    std::wstring exe = std::wstring(sys) + L"\\tar.exe";
    std::wstring cmd = L"\"" + exe + L"\" " + arguments;
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    // 大文件持续读写时允许正常完成，无进展的密码提示或挂起进程不能阻塞退出。
    IO_COUNTERS last{};
    const auto started = GetTickCount64();
    auto active = started;
    bool ok = false;
    while (!stop.stop_requested()) {
        DWORD wait = WaitForSingleObject(pi.hProcess, 500);
        if (wait == WAIT_OBJECT_0) {
            DWORD code = 1;
            ok = GetExitCodeProcess(pi.hProcess, &code) && code == 0;
            break;
        }
        IO_COUNTERS io{};
        if (wait != WAIT_TIMEOUT || !GetProcessIoCounters(pi.hProcess, &io)) break;
        auto now = GetTickCount64();
        if (last.ReadTransferCount != io.ReadTransferCount || last.WriteTransferCount != io.WriteTransferCount)
            active = now;
        if (now - active >= 120000 || now - started >= 24 * 60 * 60 * 1000) break;
        last = io;
    }
    if (!ok && WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, ERROR_CANCELLED);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    CloseHandle(pi.hProcess);
    return ok;
}

inline std::wstring Extract(const fs::path& source, CleanupIssue* issue = nullptr) {
    if (!source.has_filename()) return {};
    auto archive = fs::absolute(source).lexically_normal();
    auto base = archive.parent_path() / archive.stem();
    if (base == archive || !base.has_filename() || base.native().back() == L'.' || base.native().back() == L' ') return {};
    Staging staging(archive.parent_path(), issue);
    if (staging.Path().empty()) return {};
    const auto content = staging.Path() / L"content";
    if (!staging.Create(content, true) || !RunTar(L"-xkf \"" + archive.native() + L"\" -C \"" + content.native() + L"\"")) return {};
    return staging.Publish(content, base.native(), L"");
}

inline DWORD CALLBACK CopyProgress(LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID data) {
    return static_cast<const std::stop_token*>(data)->stop_requested() ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}

inline bool StagedFiles::CopySource(const fs::path& source, const fs::path& target, std::stop_token stop) {
    if (stop.stop_requested()) return false;
    const DWORD attrs = GetFileAttributesW(source.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    std::error_code ec;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        HANDLE handle = CreateFileW(source.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return false;
        FILE_ATTRIBUTE_TAG_INFO info{};
        const BOOL read = GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &info, sizeof(info));
        CloseHandle(handle);
        if (!read) return false;
        if (IsReparseTagNameSurrogate(info.ReparseTag)) {
            fs::copy_symlink(source, target, ec);
            return !ec && !Record(target);
        }
    }
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY))
        return CopyFileExW(source.c_str(), target.c_str(), CopyProgress, &stop, nullptr, COPY_FILE_FAIL_IF_EXISTS) &&
               !Record(target) && !stop.stop_requested();
    if (!MakeDirectory(target)) return false;
    for (fs::directory_iterator it(source, ec), end; !ec && it != end; it.increment(ec)) {
        if (!CopySource(it->path(), target / it->path().filename(), stop)) return false;
    }
    return !ec && !stop.stop_requested();
}

inline std::wstring Sources(const std::vector<std::wstring>& paths, Staging& staging, std::stop_token stop) {
    fs::path common = fs::path(paths.front()).parent_path();
    std::set<std::wstring, finder_selection::PathLess> names;
    std::set<std::wstring, finder_selection::PathLess> collisions;
    for (const auto& path : paths) {
        if (stop.stop_requested()) return {};
        fs::path item(path);
        if (!names.insert(item.filename().native()).second) collisions.insert(item.filename().native());
        if (common.root_name() != item.root_name()) common.clear();
        while (!common.empty() && item.lexically_relative(common).native().starts_with(L"..\\"))
            common = common.parent_path();
    }
    // 不把服务器名或共享名称带入 ZIP。
    if (common.root_name().native().starts_with(L"\\\\") && common == common.root_path()) common.clear();
    // 重名时保留相对层级，跨卷时只为重名项目建立独立目录。
    std::wstring arguments;
    unsigned group = 0;
    StagedFiles* copies = nullptr;
    fs::path previous;
    for (const auto& path : paths) {
        if (stop.stop_requested()) return {};
        fs::path item(path);
        auto parent = !collisions.empty() && (!common.empty() || collisions.contains(item.filename().native()))
                    ? common : item.parent_path();
        if (parent.empty()) {
            // tar 会打开工作目录。单独使用子目录，临时目录本身始终由清理句柄持有。
            parent = staging.Path() / L"sources";
            if (!group) copies = staging.CreateCopies(parent);
            if (!copies) return {};
            std::wstring label;
            do label = L"来源 " + std::to_wstring(++group); while (names.contains(label));
            auto folder = parent / label;
            if (!copies->MakeDirectory(folder) || !copies->CopySource(item, folder / item.filename(), stop)) return {};
            item = folder;
        }
        if (parent != previous) {
            arguments += L" -C \"" + (parent / L".").native() + L"\"";
            previous = parent;
        }
        arguments += L" \"./" + item.lexically_relative(parent).generic_wstring() + L"\"";
    }
    return arguments;
}

inline std::wstring Compress(const std::vector<std::wstring>& paths, const fs::path& base, std::stop_token stop = {}, CleanupIssue* issue = nullptr) {
    if (stop.stop_requested()) return {};
    const auto items = finder_selection::TopLevel(paths);
    if (items.empty() || !base.has_filename()) return {};
    auto target = base.lexically_normal();
    if (!base.has_parent_path()) {
        const fs::path first(items.front());
        target = items.size() == 1 ? first : first.parent_path() / base;
    }
    if (!target.is_absolute() || !target.has_filename()) return {};
    const std::set<std::wstring, finder_selection::PathLess> sources(items.begin(), items.end());
    for (auto parent = target.parent_path(); parent.has_filename(); parent = parent.parent_path())
        if (sources.contains(parent.native())) return {};
    Staging staging(target.parent_path(), issue);
    if (staging.Path().empty()) return {};
    const auto source = Sources(items, staging, stop);
    if (source.empty()) return {};
    const auto temporary = staging.Path() / L"archive.zip";
    if (!staging.Create(temporary, false)) return {};
    if (!RunTar(L"-a -c --options hdrcharset=UTF-8 -f \"" + temporary.native() + L"\"" + source, stop)) return {};
    return staging.Publish(temporary, target.native(), L".zip", stop);
}

}
