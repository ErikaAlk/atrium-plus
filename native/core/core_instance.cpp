#include "core_instance.h"

#include "guard_process.h"
#include "host_messages.h"
#include "launch_args.h"
#include "localization.h"
#include "log.h"
#include "win32_path.h"

#include <shellapi.h>

namespace atrium {

namespace {

constexpr wchar_t kInstanceMutex[] = L"Local\\Atrium.Core";

} // namespace

winrt::handle AcquireInstanceMutex(int& exitCode)
{
    winrt::handle mutex{CreateMutexW(nullptr, TRUE, kInstanceMutex)};
    if (!mutex) {
        exitCode = 1;
        return {};
    }
    if (GetLastError() != ERROR_ALREADY_EXISTS)
        return mutex;

    exitCode = 0;
    HWND other = FindWindowW(kHostClass, nullptr);
    if (!other)
        return {};
    if (SameExecutableWindow(other)) {
        PostMessageW(other, WM_OPEN_SETTINGS, 0, 0);
        return {};
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    winrt::handle process{OpenProcess(SYNCHRONIZE, FALSE, pid)};
    if (!process || MessageBoxW(nullptr, Tr(L"Atrium Plus is running from another location. Quit it and use the version in this folder?"), L"Atrium Plus",
                                MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) != IDYES)
        return {};
    DWORD currentPid = 0;
    GetWindowThreadProcessId(other, &currentPid);
    if (currentPid != pid || !PostMessageW(other, WM_CLOSE, 0, 0) || WaitForSingleObject(process.get(), 15000) != WAIT_OBJECT_0)
        return {};
    WaitForGuard();
    mutex.close();
    winrt::handle replacement{CreateMutexW(nullptr, TRUE, kInstanceMutex)};
    if (!replacement || GetLastError() == ERROR_ALREADY_EXISTS)
        return {};
    Log(L"core: took over from the copy at another location");
    return replacement;
}

namespace {

int RequestCoreExit()
{
    // 初始化在创建宿主窗口前就持有互斥锁。此时不能向更新程序报告已退出。
    const auto deadline = GetTickCount64() + 10000;
    HWND other = nullptr;
    while (!(other = FindWindowForExecutable(kHostClass))) {
        winrt::handle instance{OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, kInstanceMutex)};
        if (!instance)
            return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : 1;
        if (HWND host = FindWindowW(kHostClass, nullptr); host && !SameExecutableWindow(host))
            return 1;
        if (GetTickCount64() >= deadline)
            return 1;
        const DWORD status = WaitForSingleObject(instance.get(), 50);
        if (status == WAIT_OBJECT_0 || status == WAIT_ABANDONED) {
            ReleaseMutex(instance.get());
            return 0;
        }
        if (status != WAIT_TIMEOUT)
            return 1;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    winrt::handle process{OpenProcess(SYNCHRONIZE, FALSE, pid)};
    DWORD currentPid = 0;
    GetWindowThreadProcessId(other, &currentPid);
    if (!process || pid != currentPid || !SameExecutableWindow(other) || !PostMessageW(other, WM_CLOSE, 0, 0))
        return 1;
    const auto now = GetTickCount64();
    if (now >= deadline || WaitForSingleObject(process.get(), DWORD(deadline - now)) != WAIT_OBJECT_0)
        return 1;
    WaitForGuard();
    return 0;
}

} // namespace

std::optional<int> HandleLaunchCommand(const CoreLaunchOptions& launch)
{
    if (launch.uninstall) {
        if (MessageBoxW(nullptr, Tr(L"Uninstall Atrium Plus? Your personal settings and desktop widget layout will be kept."), L"Atrium Plus",
                        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND) != IDYES)
            return 0;
        wchar_t system[MAX_PATH]{};
        const UINT length = GetSystemDirectoryW(system, MAX_PATH);
        const auto directory = ExeDirectory();
        if (!length || length >= MAX_PATH || directory.empty())
            return 1;
        const std::wstring powershell = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        const std::wstring arguments = L"-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + directory + L"\\Uninstall.ps1\" -Confirmed";
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", powershell.c_str(), arguments.c_str(), nullptr, SW_HIDE)) > 32 ? 0 : 1;
    }
    if (launch.guard)
        return launch.guardPid ? RunGuard(launch.guardPid, kHostClass) : 1;
    if (!launch.exitRequested)
        return std::nullopt;
    return RequestCoreExit();
}

std::optional<SettingsDocument> ReadStartupSettings()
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
    auto file = LoadSettingsDocument(SettingsPath());
    if (file.state == SettingsFileState::Unreadable)
        return {};
    return file;
}

} // namespace atrium
