#include "core_instance.h"

#include "guard_process.h"
#include "host_messages.h"
#include "localization.h"
#include "log.h"
#include "win32_path.h"

#include <winrt/base.h>

namespace atrium {

HANDLE AcquireInstanceMutex(int& exitCode)
{
    constexpr wchar_t instanceMutex[] = L"Local\\Atrium.Core";
    winrt::handle mutex{CreateMutexW(nullptr, TRUE, instanceMutex)};
    if (!mutex) {
        exitCode = 1;
        return nullptr;
    }
    if (GetLastError() != ERROR_ALREADY_EXISTS)
        return mutex.detach();

    exitCode = 0;
    HWND other = FindWindowW(kHostClass, nullptr);
    if (!other)
        return nullptr;
    if (SameExecutableWindow(other)) {
        PostMessageW(other, WM_OPEN_SETTINGS, 0, 0);
        return nullptr;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    winrt::handle process{OpenProcess(SYNCHRONIZE, FALSE, pid)};
    if (!process || MessageBoxW(nullptr, Tr(L"Atrium Plus is running from another location. Quit it and use the version in this folder?"), L"Atrium Plus",
                                MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) != IDYES)
        return nullptr;
    DWORD currentPid = 0;
    GetWindowThreadProcessId(other, &currentPid);
    if (currentPid != pid || !PostMessageW(other, WM_CLOSE, 0, 0) || WaitForSingleObject(process.get(), 15000) != WAIT_OBJECT_0)
        return nullptr;
    WaitForGuard();
    mutex.close();
    winrt::handle replacement{CreateMutexW(nullptr, TRUE, instanceMutex)};
    if (!replacement || GetLastError() == ERROR_ALREADY_EXISTS)
        return nullptr;
    Log(L"core: took over from the copy at another location");
    return replacement.detach();
}

std::optional<Settings> ReadStartupSettings()
{
    // 已持有核心实例互斥锁，设置中心不会再开始离线写入。等已经开始的写入完成。
    winrt::handle writer{OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, L"Local\\Atrium.Settings.File")};
    if (writer) {
        const DWORD wait = WaitForSingleObject(writer.get(), 5000);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED)
            return {};
        ReleaseMutex(writer.get());
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND) {
        return {};
    }
    const auto dir = DataDirectory();
    const DWORD attributes = dir.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(dir.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY))
        return {};
    SettingsFileState state{};
    Settings settings = LoadSettingsFrom(SettingsPath(), &state);
    if (state == SettingsFileState::Unreadable)
        return {};
    return settings;
}

} // namespace atrium
