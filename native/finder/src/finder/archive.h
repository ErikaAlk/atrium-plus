#pragma once
#include <windows.h>
#include <objbase.h>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <set>
#include <stop_token>
#include <string>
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
    return !(current.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && current.dwVolumeSerialNumber == original.dwVolumeSerialNumber &&
           current.nFileIndexHigh == original.nFileIndexHigh && current.nFileIndexLow == original.nFileIndexLow;
}

// 禁止临时目录被移走。清理前再次核对路径指向的卷和文件编号，目录本身通过原句柄删除。
class Staging {
    fs::path path;
    HANDLE handle = INVALID_HANDLE_VALUE;
    CleanupIssue* issue;
    void Report(DWORD error) noexcept {
        if (issue) {
            issue->folder = std::move(path);
            issue->error = error;
        }
    }
    DWORD Cleanup() const {
        BY_HANDLE_FILE_INFORMATION original{}, current{};
        if (!GetFileInformationByHandle(handle, &original)) return GetLastError();
        const DWORD error = FileIdentity(path, current);
        if (error) return error;
        if (!SameFile(original, current)) return ERROR_FILE_INVALID;
        std::error_code ec;
        for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
            fs::remove_all(it->path(), ec);
            if (ec) return ec.value();
        }
        if (ec) return ec.value();
        FILE_DISPOSITION_INFO remove{TRUE};
        return SetFileInformationByHandle(handle, FileDispositionInfo, &remove, sizeof(remove)) ? ERROR_SUCCESS : GetLastError();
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
    ~Staging() noexcept {
        if (handle == INVALID_HANDLE_VALUE) return;
        const DWORD error = Cleanup();
        CloseHandle(handle);
        if (error) Report(error);
    }
};

inline std::wstring Publish(const fs::path& temporary, const std::wstring& base, const std::wstring& extension,
                            std::stop_token stop = {}, CleanupIssue* issue = nullptr) {
    if (base.empty() || base.back() == L'\\' || base.back() == L'/') return {};
    auto fail = [&](DWORD error) {
        if (issue) issue->publishError = error;
        return std::wstring{};
    };
    BY_HANDLE_FILE_INFORMATION original{};
    if (DWORD error = FileIdentity(temporary, original)) return fail(error);
    if (original.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return fail(ERROR_FILE_INVALID);
    int retries = 0;
    for (unsigned index = 1; index != 0 && !stop.stop_requested(); ++index) {
        auto path = Numbered(base, index) + extension;
        while (!stop.stop_requested()) {
            if (MoveFileExW(temporary.c_str(), path.c_str(), 0)) return path;
            const DWORD error = GetLastError();
            if (NameOccupied(error) || GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) break;
            // 子文件正在被读取时，目录改名也可能返回拒绝访问。只在目标确实空闲时等待，最多约一秒。
            if (GetLastError() != ERROR_FILE_NOT_FOUND || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION) || retries >= 8)
                return fail(error);
            std::mutex mutex;
            std::unique_lock lock(mutex);
            std::condition_variable_any wake;
            wake.wait_for(lock, stop, std::chrono::milliseconds(5 << retries++), [] { return false; });
            if (stop.stop_requested()) return {};
            BY_HANDLE_FILE_INFORMATION current{};
            if (DWORD read = FileIdentity(temporary, current)) return fail(read);
            if (!SameFile(original, current)) return fail(ERROR_FILE_INVALID);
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
    if (!CreateDirectoryW(content.c_str(), nullptr) || !RunTar(L"-xkf \"" + archive.native() + L"\" -C \"" + content.native() + L"\"")) return {};
    return Publish(content, base.native(), L"", {}, issue);
}

inline DWORD CALLBACK CopyProgress(LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID data) {
    return static_cast<const std::stop_token*>(data)->stop_requested() ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}

inline bool CopySource(const fs::path& source, const fs::path& target, std::stop_token stop) {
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
            return !ec;
        }
    }
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY))
        return CopyFileExW(source.c_str(), target.c_str(), CopyProgress, &stop, nullptr, COPY_FILE_FAIL_IF_EXISTS) && !stop.stop_requested();
    if (!CreateDirectoryW(target.c_str(), nullptr)) return false;
    for (fs::directory_iterator it(source, ec), end; !ec && it != end; it.increment(ec)) {
        if (!CopySource(it->path(), target / it->path().filename(), stop)) return false;
    }
    return !ec && !stop.stop_requested();
}

inline std::wstring Sources(const std::vector<std::wstring>& paths, const fs::path& staging, std::stop_token stop) {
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
    fs::path previous;
    for (const auto& path : paths) {
        if (stop.stop_requested()) return {};
        fs::path item(path);
        auto parent = !collisions.empty() && (!common.empty() || collisions.contains(item.filename().native()))
                    ? common : item.parent_path();
        if (parent.empty()) {
            // tar 会打开工作目录。单独使用子目录，临时目录本身始终由清理句柄持有。
            parent = staging / L"sources";
            if (!group && !CreateDirectoryW(parent.c_str(), nullptr)) return {};
            std::wstring label;
            do label = L"来源 " + std::to_wstring(++group); while (names.contains(label));
            auto folder = parent / label;
            if (!CreateDirectoryW(folder.c_str(), nullptr)) return {};
            if (!CopySource(item, folder / item.filename(), stop)) return {};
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
    const auto source = Sources(items, staging.Path(), stop);
    if (source.empty()) return {};
    const auto temporary = staging.Path() / L"archive.zip";
    if (!RunTar(L"-a -c --options hdrcharset=UTF-8 -f \"" + temporary.native() + L"\"" + source, stop)) return {};
    return Publish(temporary, target.native(), L".zip", stop, issue);
}

}
