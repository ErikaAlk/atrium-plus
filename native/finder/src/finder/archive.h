#pragma once
#include <windows.h>
#include <objbase.h>
#include <filesystem>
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

// 只清理本次独占创建的目录。成功时目录或文件在同一卷上改名，不覆盖已有内容。
class Staging {
public:
    fs::path path;
    explicit Staging(const fs::path& parent) {
        GUID id{};
        wchar_t name[40]{};
        if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, ARRAYSIZE(name))) return;
        auto candidate = parent / (std::wstring(L".Atrium-") + name);
        if (CreateDirectoryW(candidate.c_str(), nullptr)) path = std::move(candidate);
    }
    Staging(const Staging&) = delete;
    Staging& operator=(const Staging&) = delete;
    ~Staging() {
        if (!path.empty()) fs::remove_all(path);
    }
};

inline std::wstring Publish(const fs::path& temporary, const std::wstring& base, const std::wstring& extension) {
    if (base.empty() || base.back() == L'\\' || base.back() == L'/') return {};
    for (unsigned index = 1; index != 0; ++index) {
        auto path = Numbered(base, index) + extension;
        if (MoveFileExW(temporary.c_str(), path.c_str(), 0)) return path;
        const auto error = GetLastError();
        if (!NameOccupied(error) && GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return {};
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

inline std::wstring Extract(const fs::path& source) {
    if (!source.has_filename()) return {};
    auto archive = fs::absolute(source).lexically_normal();
    auto base = archive.parent_path() / archive.stem();
    if (base == archive || !base.has_filename() || base.native().back() == L'.' || base.native().back() == L' ') return {};
    Staging staging(archive.parent_path());
    if (staging.path.empty() || !RunTar(L"-xkf \"" + archive.native() + L"\" -C \"" + staging.path.native() + L"\"")) return {};
    auto result = Publish(staging.path, base.native(), L"");
    if (!result.empty()) staging.path.clear();
    return result;
}

inline std::wstring Sources(const std::vector<std::wstring>& paths, const fs::path& staging, std::stop_token stop) {
    fs::path common = fs::path(paths.front()).parent_path();
    std::set<std::wstring, finder_selection::PathLess> names;
    std::set<std::wstring, finder_selection::PathLess> collisions;
    for (const auto& path : paths) {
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
            std::wstring label;
            do label = L"来源 " + std::to_wstring(++group); while (names.contains(label));
            auto folder = staging / label;
            if (!CreateDirectoryW(folder.c_str(), nullptr)) return {};
            std::error_code ec;
            fs::copy(item, folder / item.filename(), fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
            if (ec) return {};
            parent = staging;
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

inline std::wstring Compress(const std::vector<std::wstring>& paths, const fs::path& base, std::stop_token stop = {}) {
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
    Staging staging(target.parent_path());
    if (staging.path.empty()) return {};
    const auto source = Sources(items, staging.path, stop);
    if (source.empty()) return {};
    const auto temporary = staging.path / L"archive.zip";
    if (!RunTar(L"-a -c --options hdrcharset=UTF-8 -f \"" + temporary.native() + L"\"" + source, stop)) return {};
    return Publish(temporary, target.native(), L".zip");
}

}
