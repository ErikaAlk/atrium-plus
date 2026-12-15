// Atrium: the resident process. Owns the glass bar, its popups, the desktop
// widgets, the tray icon and the settings pipe. Explorer's taskbar stays
// unless the user hides it (setting hideTaskbar, shell/system_chrome.h; D37).

#include "app_handlers.h"
#include "app_launch.h"
#include "app_runtime.h"
#include "crash_dump.h"
#include "host_messages.h"
#include "launch_args.h"
#include "localization.h"
#include "log.h"
#include "render/capture.h"
#include "resource.h"
#include "settings.h"
#include "settings_document.h"
#include "settings_server.h"
#include "shell/app_registration.h"
#include "shell/system_chrome.h"
#include "shell/task_model.h"
#include "shell/tray_model.h"
#include "shell/update_checker.h"

#include <windows.h>
#include <dbt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wtsapi32.h>

#include <winrt/Windows.Foundation.h>

#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace atrium;

namespace {

std::optional<SettingsDocument> ReadStartupSettings()
{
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

LRESULT CALLBACK HostProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (g_app.tasks && g_app.tasks->HandleMessage(m, w, l))
        return 0;
    if (m == g_app.taskbarCreated && m != 0) {
        HandleTaskbarCreated();
        return 0;
    }
    LRESULT result = 0;
    if (HandleUiAndStatusMessage(h, m, w, l, result))
        return result;
    if (HandleSystemAndLifecycleMessage(h, m, w, l, result))
        return result;
    return DefWindowProcW(h, m, w, l);
}

void CreateHostWindow(HINSTANCE instance)
{
    WNDCLASSEXW wc{sizeof(wc)};
    wc.hInstance = instance;
    wc.lpfnWndProc = HostProc;
    wc.lpszClassName = kHostClass;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_ATRIUM));
    wc.hIconSm = static_cast<HICON>(
        LoadImageW(instance, MAKEINTRESOURCEW(IDI_ATRIUM), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    if (!wc.hIconSm)
        wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);
    g_app.host = CreateWindowExW(WS_EX_TOOLWINDOW, kHostClass, L"Atrium", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    if (g_app.host && !WTSRegisterSessionNotification(g_app.host, NOTIFY_FOR_THIS_SESSION))
        Log(L"core: session notifications unavailable (%lu)", GetLastError());
    g_app.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(g_app.host, g_app.taskbarCreated, MSGFLT_ALLOW, nullptr);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    SetLanguage(L"auto");
    if (PWSTR profile = nullptr; SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &profile))) {
        SetCurrentDirectoryW(profile);
        CoTaskMemFree(profile);
    }
    int argumentCount = 0;
    auto* startupArguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (!startupArguments)
        return 1;
    std::vector<std::wstring> args(startupArguments, startupArguments + argumentCount);
    LocalFree(static_cast<HLOCAL>(startupArguments));
    const atrium::CoreLaunchOptions launch = atrium::ParseCoreLaunchOptions(args);
    g_app.readyEvent = launch.readyEvent;
    if (const std::optional<int> code = HandleLaunchCommand(launch, instance))
        return *code;
    int instanceExit = 0;
    winrt::handle mutex{AcquireInstanceMutex(instanceExit, launch.replace)};
    if (!mutex)
        return instanceExit;

    winrt::init_apartment(winrt::apartment_type::single_threaded);
    SetCurrentProcessExplicitAppUserModelID(kAppId);
    g_app.instance = instance;
    Log(L"core: starting");
    auto initial = ReadStartupSettings();
    if (!initial) {
        Log(L"core: settings file could not be read, startup stopped before changing the desktop");
        if (g_app.readyEvent.empty())
            MessageBoxW(nullptr, Tr(L"Could not read the settings file. The original file was kept. Please try again."), L"Atrium Plus", MB_OK | MB_ICONERROR);
        ShutdownLog();
        ReleaseMutex(mutex.get());
        return 1;
    }
    if (LowIntegrity())
        Log(L"core: running at low integrity (Atrium.exe has a Low label?): settings cannot be saved, the Windows key is left alone");
    RegisterApplication(ExeDir());
    InstallCrashHandlers(&SystemChrome::EmergencyRestore);
    g_app.chrome = std::make_unique<SystemChrome>();

    CreateHostWindow(instance);

    auto& settings = initial->settings;
    SetLanguage(settings.language);
    SyncGlassAppearance();
    std::thread startupThread = StartLogonUpdate(settings);
    if (!settings.pins) {
        settings.pins = TaskModel::ImportWindowsPins();
        Log(L"core: imported %zu Windows taskbar pins", settings.pins->size());
    }
    g_app.capturable = launch.debugCapturable;
    SetRemoteVisible(settings.remoteVisible);
    if (settings.remoteVisible)
        Log(L"core: remote-control mode on: Atrium shows in every capture, the glass shows the wallpaper");

    InitializeSubsystems(instance, *initial);
    initial.reset();
    AddTrayIcon();
    UpdateStatus();
    g_app.brightnessNotify = RegisterPowerSettingNotification(g_app.host, &kBrightnessSetting, DEVICE_NOTIFY_WINDOW_HANDLE);
    DEV_BROADCAST_DEVICEINTERFACE_W volumeInterface{sizeof(DEV_BROADCAST_DEVICEINTERFACE_W)};
    volumeInterface.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    volumeInterface.dbcc_classguid = kVolumeInterface;
    g_app.usbNotify = RegisterDeviceNotificationW(g_app.host, &volumeInterface, DEVICE_NOTIFY_WINDOW_HANDLE);
    if (!g_app.usbNotify)
        Log(L"usb: could not register for volume notifications (%lu)", GetLastError());
    SetTimer(g_app.host, kStatusTimer, kStatusMs, nullptr);
    g_app.tray->Refresh();
    if (!g_app.readyEvent.empty()) {
        SetTimer(g_app.host, kReadyTimer, 50, nullptr);
        PostMessageW(g_app.host, WM_ATRIUM_SERVER_READY, 0, 0);
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    ShutdownApp(mutex.detach(), startupThread);
    return 0;
}
