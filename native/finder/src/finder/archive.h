#pragma once
#include <windows.h>
#include <objbase.h>
#include <string>
#include <vector>

namespace finder_archive {

inline bool NameOccupied(DWORD error) {
    return error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS;
}

inline std::wstring Numbered(const std::wstring& base, unsigned index) {
    return index == 1 ? base : base + L" " + std::to_wstring(index);
}

inline std::wstring CreateDestination(const std::wstring& base) {
    if (base.empty() || base.back() == L'\\' || base.back() == L'/') return {};
    for (unsigned index = 1; index != 0; ++index) {
        auto path = Numbered(base, index);
        if (CreateDirectoryW(path.c_str(), nullptr)) return path;
        if (!NameOccupied(GetLastError())) return {};
    }
    return {};
}

inline std::wstring Publish(const std::wstring& temporary, const std::wstring& base) {
    for (unsigned index = 1; index != 0; ++index) {
        auto path = Numbered(base, index) + L".zip";
        if (MoveFileExW(temporary.c_str(), path.c_str(), 0)) return path;
        if (!NameOccupied(GetLastError())) return {};
    }
    return {};
}

inline bool RunTar(const std::wstring& arguments) {
    wchar_t sys[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(sys, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    std::wstring exe = std::wstring(sys) + L"\\tar.exe";
    std::wstring cmd = L"\"" + exe + L"\" " + arguments;
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    DWORD code = 1;
    const bool ok = WaitForSingleObject(pi.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                    GetExitCodeProcess(pi.hProcess, &code) && code == 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return ok;
}

inline std::wstring Compress(const std::vector<std::wstring>& paths, const std::wstring& base) {
    const auto slash = base.find_last_of(L'\\');
    if (paths.empty() || slash == std::wstring::npos || slash + 1 == base.size()) return {};
    std::wstring source;
    for (const auto& path : paths) {
        auto pos = path.find_last_of(L'\\');
        if (pos == std::wstring::npos || pos + 1 == path.size()) return {};
        source += L" -C \"" + path.substr(0, pos + 1) + L".\" \"./" + path.substr(pos + 1) + L"\"";
    }
    // 在目标卷上独占创建工作目录，压缩完成后再以不覆盖的方式移动文件。
    GUID id{};
    wchar_t name[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, ARRAYSIZE(name))) return {};
    const auto staging = base.substr(0, slash + 1) + L".Atrium-" + name;
    if (!CreateDirectoryW(staging.c_str(), nullptr)) return {};
    const auto temporary = staging + L"\\archive.zip";
    std::wstring result;
    if (RunTar(L"-a -c --options hdrcharset=UTF-8 -f \"" + temporary + L"\"" + source))
        result = Publish(temporary, base);
    if (result.empty()) DeleteFileW(temporary.c_str());
    RemoveDirectoryW(staging.c_str());
    return result;
}

}
