#include "shell/app_processes.h"
#include "shell/app_version.h"
#include "shell/task_model.h"
#include "shell/task_rules.h"
#include "ui/stage_state.h"

#include <windows.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <vector>

using namespace atrium;
namespace fs = std::filesystem;

namespace {
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

void Require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

Handle Spawn(const fs::path& exe, const std::vector<std::wstring>& arguments)
{
    std::wstring command = L"\"" + exe.wstring() + L"\"";
    for (const auto& argument : arguments)
        command += L" \"" + argument + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    Require(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != FALSE,
            "start isolated probe process");
    CloseHandle(process.hThread);
    return Handle(process.hProcess, CloseHandle);
}

Handle FindProcess(const fs::path& exe)
{
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0), CloseHandle);
    Require(snapshot.get() != INVALID_HANDLE_VALUE, "snapshot probe processes");
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(snapshot.get(), &entry); more; more = Process32NextW(snapshot.get(), &entry)) {
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, entry.th32ProcessID), CloseHandle);
        wchar_t path[32768]{};
        DWORD length = ARRAYSIZE(path);
        if (process && WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT && QueryFullProcessImageNameW(process.get(), 0, path, &length) &&
            _wcsicmp(path, exe.c_str()) == 0)
            return process;
    }
    return Handle(nullptr, CloseHandle);
}

struct Fixture {
    fs::path root;
    std::vector<fs::path> copies;
    std::vector<Handle> children;

    Fixture()
    {
        wchar_t temporary[MAX_PATH]{};
        Require(GetTempPathW(ARRAYSIZE(temporary), temporary) != 0, "read temporary directory");
        root = fs::path(temporary) / (L"Atrium-process-tests-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        fs::create_directory(root);
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    fs::path Copy(const fs::path& source, const wchar_t* directory, const wchar_t* name)
    {
        const auto folder = root / directory;
        fs::create_directory(folder);
        const auto destination = folder / name;
        fs::copy_file(source, destination);
        copies.push_back(destination);
        return destination;
    }

    ~Fixture()
    {
        // Cleanup only disposable probe copies, even if a check failed halfway through.
        for (auto& process : children) {
            TerminateProcess(process.get(), ERROR_PROCESS_ABORTED);
            WaitForSingleObject(process.get(), 5000);
        }
        for (const auto& copy : copies)
            while (auto process = FindProcess(copy)) {
                TerminateProcess(process.get(), ERROR_PROCESS_ABORTED);
                if (WaitForSingleObject(process.get(), 5000) != WAIT_OBJECT_0)
                    break;
            }
        std::error_code ignored;
        for (const auto& copy : copies) {
            fs::remove(copy, ignored);
            fs::remove(copy.parent_path(), ignored);
        }
        fs::remove(root, ignored);
    }
};

void CheckSharedFolders()
{
    auto known = [](REFKNOWNFOLDERID id) {
        PWSTR raw = nullptr;
        const HRESULT hr = SHGetKnownFolderPath(id, 0, nullptr, &raw);
        const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> guard(raw, CoTaskMemFree);
        Require(SUCCEEDED(hr) && raw != nullptr, "query known folder path");
        return fs::path(raw);
    };
    wchar_t buffer[MAX_PATH]{};
    Require(GetWindowsDirectoryW(buffer, ARRAYSIZE(buffer)) != 0, "read Windows directory");
    const fs::path windowsDir(buffer);
    Require(GetSystemDirectoryW(buffer, ARRAYSIZE(buffer)) != 0, "read System32 directory");
    const fs::path systemDir(buffer);
    Require(GetTempPathW(ARRAYSIZE(buffer), buffer) != 0, "read temporary directory");
    const fs::path tempDir(buffer);
    const fs::path programFiles = known(FOLDERID_ProgramFiles);
    const fs::path downloads = known(FOLDERID_Downloads);
    const fs::path localAppData = known(FOLDERID_LocalAppData);

    Require(IsSharedAppFolder(L""), "empty folder is treated as shared");
    Require(IsSharedAppFolder(L"C:\\"), "drive root is treated as shared");
    Require(IsSharedAppFolder(L"c:/"), "drive root with forward slash is treated as shared");
    Require(IsSharedAppFolder(windowsDir.wstring()), "Windows directory root is shared");
    Require(!IsSharedAppFolder((windowsDir / L"CustomApp").wstring()), "Windows subdirectory outside System32/SysWOW64 is allowed");
    Require(IsSharedAppFolder(systemDir.wstring()), "System32 is shared");
    Require(IsSharedAppFolder((systemDir / L"WindowsPowerShell\\v1.0\\").wstring()), "System32 subdirectory is shared");
    Require(IsSharedAppFolder((systemDir.wstring() + L"/WindowsPowerShell//v1.0")), "normalized System32 subdirectory is shared");
    if (GetSystemWow64DirectoryW(buffer, ARRAYSIZE(buffer)) != 0) {
        const fs::path sysWow64(buffer);
        Require(IsSharedAppFolder(sysWow64.wstring()), "SysWOW64 is shared");
        Require(IsSharedAppFolder((sysWow64 / L"WindowsPowerShell\\v1.0\\").wstring()), "SysWOW64 subdirectory is shared");
    }
    Require(IsSharedAppFolder(programFiles.wstring()), "Program Files root is shared");
    Require(IsSharedAppFolder(downloads.wstring()), "Downloads root is shared");
    Require(IsSharedAppFolder(tempDir.wstring()), "Temp root is shared");
    Require(!IsSharedAppFolder(L"C:\\Program Files\\MyApp\\"), "dedicated Program Files app folder is not shared");
    Require(!IsSharedAppFolder((programFiles / L"MyApp").wstring()), "Program Files app subfolder is not shared");
    Require(!IsSharedAppFolder((localAppData / L"Programs\\MyApp\\").wstring()), "LocalAppData Programs app folder is not shared");
}

void CheckTermination(const fs::path& self)
{
    Require(!CanTerminateApp({}), "missing identity is disabled");
    Require(!CanTerminateApp({L"C:\\Windows\\EXPLORER.EXE", {}}), "Explorer is protected regardless of case");
    Require(!CanTerminateApp({L"C:\\Windows\\System32\\ApplicationFrameHost.exe", L"app!id"}), "shared UWP host is protected");
    Require(CanTerminateApp({{}, L"package!app"}), "packaged apps can use AUMID alone");

    Fixture fixture;
    Require(!IsSharedAppFolder((fixture.root / L"app").wstring()), "isolated test app folder is not shared");
    const auto app = fixture.Copy(self, L"app", L"probe.exe");
    // The app starts a helper from its own folder, which starts another program from elsewhere.
    const auto helper = fixture.Copy(self, L"app\\bin", L"helper.exe");
    const auto grandchild = fixture.Copy(self, L"game", L"background.exe");
    const auto unrelated = fixture.Copy(self, L"unrelated", L"probe.exe");
    const auto shell = fixture.Copy(self, L"shell", L"explorer.exe");
    const auto eventName = L"Local\\AtriumProcessTests-" + std::to_wstring(GetCurrentProcessId());
    Handle ready(CreateEventW(nullptr, TRUE, FALSE, eventName.c_str()), CloseHandle);
    Require(bool(ready), "create probe readiness event");
    fixture.children.push_back(Spawn(app, {L"--probe", eventName, helper.wstring(), grandchild.wstring()}));
    Require(WaitForSingleObject(ready.get(), 5000) == WAIT_OBJECT_0, "helper tree is ready");
    fixture.children.push_back(FindProcess(helper));
    fixture.children.push_back(FindProcess(grandchild));
    Require(bool(fixture.children[1]) && bool(fixture.children[2]), "capture helper tree handles");
    fixture.children.push_back(Spawn(app, {L"--probe", eventName}));
    fixture.children.push_back(Spawn(unrelated, {L"--probe", eventName}));
    fixture.children.push_back(Spawn(shell, {L"--probe", eventName}));

    std::wstring upperPath = app.wstring();
    CharUpperBuffW(upperPath.data(), DWORD(upperPath.size()));
    const AppProcessIdentity target{upperPath, {}};
    Require(TerminateAppProcesses({&target, 1}), "end application and background processes");
    for (size_t i : {0, 1, 3})
        Require(WaitForSingleObject(fixture.children[i].get(), 5000) == WAIT_OBJECT_0, "app, its helper and background instance exit");
    Require(WaitForSingleObject(fixture.children[2].get(), 0) == WAIT_TIMEOUT, "a program the app started from elsewhere stays alive");
    Require(WaitForSingleObject(fixture.children[4].get(), 0) == WAIT_TIMEOUT, "same filename in another directory stays alive");

    const AppProcessIdentity shellTarget{shell.wstring(), {}};
    Require(TerminateAppProcesses({&shellTarget, 1}), "protected hosts are skipped");
    Require(WaitForSingleObject(fixture.children[5].get(), 0) == WAIT_TIMEOUT, "Explorer process is never terminated");
    const AppProcessIdentity selfTarget{self.wstring(), {}};
    Require(TerminateAppProcesses({&selfTarget, 1}), "current process is protected");
    Require(WaitForSingleObject(fixture.children[4].get(), 0) == WAIT_TIMEOUT, "current process descendants stay alive when it is skipped");
}

IconImage MakeBadge(int size, uint8_t r, uint8_t g, uint8_t b, bool splitPattern = false)
{
    IconImage img;
    img.width = img.height = size;
    img.bgra.assign(static_cast<size_t>(size) * static_cast<size_t>(size) * 4, 0);
    const int pad = size / 8;
    for (int y = pad; y < size - pad; ++y) {
        for (int x = pad; x < size - pad; ++x) {
            const size_t off = (static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)) * 4;
            const bool rightHalf = splitPattern && x >= size / 2;
            img.bgra[off + 0] = rightHalf ? r : b;
            img.bgra[off + 1] = g;
            img.bgra[off + 2] = rightHalf ? b : r;
            img.bgra[off + 3] = 255;
        }
    }
    return img;
}

void CheckTaskRules()
{
    Require(IsTaskbarWindowCandidate(WS_OVERLAPPEDWINDOW, 0, false, false, 1200, 800), "normal overlapped window is accepted");
    Require(IsTaskbarWindowCandidate(WS_OVERLAPPEDWINDOW, 0, false, true, 0, 0), "iconic window with zero rect is accepted");
    Require(IsTaskbarWindowCandidate(WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX, 0, false, false, 1280, 720),
            "frameless Chrome/Electron window with WS_SYSMENU|WS_MINIMIZEBOX is accepted");
    Require(IsTaskbarWindowCandidate(WS_POPUP, WS_EX_TOPMOST, false, false, 800, 600), "large frameless WS_POPUP window is accepted");
    Require(!IsTaskbarWindowCandidate(WS_POPUP, WS_EX_TOPMOST, false, false, 200, 60), "small floating horizontal WS_POPUP widget is rejected");
    Require(!IsTaskbarWindowCandidate(WS_POPUP, WS_EX_TOPMOST, false, false, 64, 64), "small floating 64x64 WS_POPUP widget is rejected");
    Require(!IsTaskbarWindowCandidate(WS_POPUP, WS_EX_NOACTIVATE, false, false, 120, 240), "small floating vertical WS_POPUP widget is rejected");
    Require(!IsTaskbarWindowCandidate(WS_OVERLAPPEDWINDOW, WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_APPWINDOW, false, false, 1920, 1080),
            "click-through layered overlay is rejected");
    Require(!IsTaskbarWindowCandidate(WS_OVERLAPPEDWINDOW, WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_APPWINDOW, false, false, 1200, 800),
            "WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE is rejected even with WS_EX_APPWINDOW");
    Require(!IsTaskbarWindowCandidate(WS_OVERLAPPEDWINDOW, 0, false, false, 0, 0), "zero-size non-iconic window is rejected");
    Require(!IsTaskbarWindowCandidate(WS_OVERLAPPEDWINDOW, 0, true, false, 800, 600), "owned window without WS_EX_APPWINDOW is rejected");
    Require(IsTaskbarWindowCandidate(WS_OVERLAPPEDWINDOW, WS_EX_APPWINDOW, true, false, 800, 600), "owned window with WS_EX_APPWINDOW is accepted");

    Require(AllowsMultipleWindows(PinnedApp{L"Explorer", L"C:\\Windows\\explorer.exe", {}, L"Microsoft.Windows.Explorer", std::nullopt}),
            "Explorer defaults to multiple windows when unspecified");
    Require(!AllowsMultipleWindows(PinnedApp{L"Explorer", L"C:\\Windows\\explorer.exe", {}, L"Microsoft.Windows.Explorer", false}),
            "explicit multipleWindows=false overrides Explorer default");
    Require(!AllowsMultipleWindows(PinnedApp{L"Explorer", {}, {}, L"Microsoft.Windows.Explorer", false}),
            "explicit multipleWindows=false overrides Explorer AUMID default");
    Require(AllowsMultipleWindows(PinnedApp{L"Chrome", L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe", {}, {}, std::nullopt}),
            "browsers default to multiple windows when unspecified");
    Require(!AllowsMultipleWindows(PinnedApp{L"Notes", L"C:\\Apps\\notes.exe", {}, {}, std::nullopt}),
            "other desktop apps default to single-window activation");
    Require(AllowsMultipleWindows(PinnedApp{L"Notes", L"C:\\Apps\\notes.exe", {}, {}, true}),
            "explicit multipleWindows=true enables new windows for other apps");

    const IconImage badge32 = MakeBadge(32, 220, 40, 40);
    const IconImage badge64 = MakeBadge(64, 220, 40, 40);
    const IconImage blue64 = MakeBadge(64, 40, 40, 220);
    const IconImage split64 = MakeBadge(64, 220, 40, 40, true);
    const IconImage empty;
    Require(!ImagesVisuallyDifferent(badge32, badge64), "identical badge at 32x32 and 64x64 compares equal");
    Require(ImagesVisuallyDifferent(badge32, blue64), "red vs blue badges compare different");
    Require(ImagesVisuallyDifferent(badge64, split64), "distinct badge patterns compare different");
    Require(!ImagesVisuallyDifferent(empty, empty), "two empty images compare safe and equal");
    Require(ImagesVisuallyDifferent(empty, badge32), "empty vs valid image is safe");
}

using Window = std::unique_ptr<std::remove_pointer_t<HWND>, decltype(&DestroyWindow)>;

void StageProbe(const std::wstring& name)
{
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    auto create = [](const std::wstring& title) {
        Window window(CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_APPWINDOW, L"STATIC", title.c_str(), WS_OVERLAPPEDWINDOW | WS_MINIMIZE | WS_VISIBLE, 0, 0, 400,
                                      300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr),
                      DestroyWindow);
        Require(window && IsIconic(window.get()), "create a minimized probe window");
        return window;
    };
    const auto window = create(name);
    const auto second = create(name + L"-second");
    winrt::com_ptr<IPropertyStore> props;
    winrt::check_hresult(SHGetPropertyStoreForWindow(window.get(), IID_PPV_ARGS(props.put())));
    PROPVARIANT app{};
    winrt::check_hresult(InitPropVariantFromString(L"Atrium.Stage.Original", &app));
    winrt::check_hresult(props->SetValue(PKEY_AppUserModel_ID, app));
    PropVariantClear(&app);
    Handle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str()), CloseHandle);
    Require(window && IsIconic(window.get()) && ready && SetEvent(ready.get()), "create minimized stage probe");
    Require(SetTimer(window.get(), 1, 10000, nullptr) != 0, "bound stage probe lifetime");
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0 && msg.message != WM_CLOSE && msg.message != WM_TIMER)
        DispatchMessageW(&msg);
    winrt::check_hresult(props->SetValue(PKEY_AppUserModel_ID, app));
}

void CheckStageRecovery(const wchar_t* self)
{
    winrt::init_apartment();
    const auto name = L"Atrium-stage-test-" + std::to_wstring(GetCurrentProcessId());
    Handle ready(CreateEventW(nullptr, FALSE, FALSE, name.c_str()), CloseHandle);
    Require(bool(ready), "create stage readiness event");
    const auto process = Spawn(self, {L"--stage-probe", name});
    Require(WaitForSingleObject(ready.get(), 5000) == WAIT_OBJECT_0, "wait for stage probe");
    HWND h = FindWindowW(L"STATIC", name.c_str());
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(h, &pid);
    Require(tid && pid == GetProcessId(process.get()) && IsIconic(h), "inspect only the isolated minimized window");
    const Window host(CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr), DestroyWindow);
    Require(bool(host), "create stage test host");
    TaskModel model(host.get(), {});
    model.SetShowRunning(false);
    const auto items = model.Snapshot(true);
    const auto task = std::ranges::find_if(items, [h](const TaskItem& item) { return std::ranges::find(item.windows, h) != item.windows.end(); });
    Require(task != items.end(), "the initial full task snapshot includes the minimized probe");
    namespace json = winrt::Windows::Data::Json;
    json::JsonObject record;
    record.SetNamedValue(L"hwnd", json::JsonValue::CreateNumberValue(double(reinterpret_cast<uintptr_t>(h))));
    record.SetNamedValue(L"key", json::JsonValue::CreateStringValue(task->key));
    const auto legacy = ReadStageWindow(record, items);
    Require(legacy && legacy->key == StageWindowKey(task->key, h), "legacy application key resolves to its window");
    Require(!ReadStageWindow(record, model.Snapshot()), "a legacy record requires its matching task");
    record.SetNamedValue(L"key", json::JsonValue::CreateStringValue(StageWindowKey(L"other.exe", h)));
    Require(!ReadStageWindow(record, items), "a reused window handle must not restore another application");
    const auto key = StageWindowKey(task->key, h);
    record.SetNamedValue(L"key", json::JsonValue::CreateStringValue(key));
    Require(ReadStageWindow(record, items).has_value(), "legacy per-window key remains valid");
    record.SetNamedValue(L"key", json::JsonValue::CreateStringValue(StageWindowKey(task->key, host.get())));
    Require(!ReadStageWindow(record, items), "legacy key must identify the same handle");
    auto marker = MarkStageWindow(h);
    Require(bool(marker), "associate a lifetime token with the stage probe");
    const auto owner = StageWindowOwner(h);
    const auto saved = WriteStageWindow(h, key, owner, marker.get_deleter().token).Stringify();
    const auto restored = ReadStageWindow(json::JsonObject::Parse(saved), items);
    Require(restored && restored->window == h && restored->owner == owner && restored->key == key, "read back the original window identity");
    Require(ReadStageWindow(json::JsonObject::Parse(saved), model.Snapshot()).has_value(), "token identifies a window absent from the task list");
    Require(task->key == L"atrium.stage.original", "the window has an explicit unpinned AUMID");
    model.SetPins({PinnedApp{L"Stage probe", self, {}, L"Atrium.Stage.Probe"}});
    const auto pinned = model.Snapshot(true);
    const auto pinnedKey = StageWindowKey(L"atrium.stage.probe", h);
    Require(!pinned.empty() && pinned.front().pinned && pinned.front().key == L"atrium.stage.probe" &&
                std::ranges::find(pinned.front().windows, h) != pinned.front().windows.end(),
            "matching by executable changes the task grouping");
    const auto pinnedRecord = WriteStageWindow(h, pinnedKey, owner, marker.get_deleter().token);
    const auto repinned = ReadStageWindow(json::JsonObject::Parse(saved), pinned);
    Require(repinned && repinned->key == pinnedKey, "pinning changes the task key of an authenticated window");
    const HWND second = FindWindowW(L"STATIC", (name + L"-second").c_str());
    Require(second && second != h && StageWindowOwner(second) == owner && IsIconic(second), "both windows belong to the same probe thread");
    auto secondMarker = MarkStageWindow(second);
    Require(bool(secondMarker), "mark the second probe window");
    const auto secondPinnedKey = StageWindowKey(pinned.front().key, second);
    const auto secondRecord = WriteStageWindow(second, secondPinnedKey, owner, secondMarker.get_deleter().token);
    model.SetPins({});
    const auto unpinned = model.Snapshot(true);
    const auto migrated = ReadStageWindow(json::JsonObject::Parse(pinnedRecord.Stringify()), unpinned);
    if (!migrated || migrated->key != key)
        throw std::runtime_error("an authenticated window regains its original application key after unpinning");
    const auto secondMigrated = ReadStageWindow(secondRecord, unpinned);
    if (!secondMigrated || secondMigrated->key == secondPinnedKey)
        throw std::runtime_error("the second window regains its executable key");
    json::JsonObject state;
    json::JsonArray sets;
    json::JsonArray group;
    group.Append(json::JsonValue::CreateStringValue(secondPinnedKey));
    group.Append(json::JsonValue::CreateStringValue(pinnedKey));
    sets.Append(group);
    state.SetNamedValue(L"sets", sets);
    const auto groups = ReadStageGroups(json::JsonObject::Parse(state.Stringify()), {*migrated, *secondMigrated});
    Require(groups == std::vector<std::vector<std::wstring>>{{secondMigrated->key, key}}, "recent group and window order survive unpinning");
    record = json::JsonObject::Parse(pinnedRecord.Stringify());
    record.SetNamedValue(L"key", json::JsonValue::CreateStringValue(secondPinnedKey));
    Require(!ReadStageWindow(record, unpinned), "the saved key must refer to its own handle");
    record.SetNamedValue(L"hwnd", json::JsonValue::CreateNumberValue(double(reinterpret_cast<uintptr_t>(second))));
    Require(!ReadStageWindow(record, unpinned), "another window of the same thread must not inherit a stale token");
    record = json::JsonObject::Parse(pinnedRecord.Stringify());
    for (const auto* field : {L"pid", L"tid", L"token"})
        record.Remove(field);
    Require(!ReadStageWindow(record, unpinned) && ReadStageWindow(record, pinned), "legacy records require an exact grouping key");
    secondMarker.reset();
    for (const auto* field : {L"key", L"hwnd"}) {
        record = json::JsonObject::Parse(saved);
        record.SetNamedValue(field, json::JsonValue::CreateBooleanValue(true));
        Require(!ReadStageWindow(record, items), "reject incorrectly typed window data");
    }
    for (const auto* field : {L"pid", L"tid", L"token"}) {
        record = json::JsonObject::Parse(saved);
        record.SetNamedValue(field, json::JsonValue::CreateNumberValue(record.GetNamedNumber(field) + 1));
        Require(!ReadStageWindow(record, items), "reject a different owner or window token");
        record.Remove(field);
        Require(!ReadStageWindow(record, items), "reject partial window identity");
        record.SetNamedValue(field, json::JsonValue::CreateStringValue(L"invalid"));
        Require(!ReadStageWindow(record, items), "reject incorrectly typed window identity");
    }
    record = json::JsonObject::Parse(saved);
    for (const double invalid : {-1.0, 0.0, 1e100, 0x1p64, double(reinterpret_cast<uintptr_t>(h)) + 0.5}) {
        record.SetNamedValue(L"hwnd", json::JsonValue::CreateNumberValue(invalid));
        Require(!ReadStageWindow(record, items), "reject invalid handle numbers before conversion");
    }
    marker.reset();
    Require(!StageWindowToken(h) && !ReadStageWindow(json::JsonObject::Parse(saved), items), "even matching owner IDs require the saved window token");
    Require(PostMessageW(h, WM_CLOSE, 0, 0) && WaitForSingleObject(process.get(), 5000) == WAIT_OBJECT_0, "close the stage probe");
    std::cout << "PASS: stage recovery with an isolated minimized window\n";
}

void CheckAppVersion()
{
    wchar_t system[MAX_PATH]{};
    Require(GetSystemDirectoryW(system, ARRAYSIZE(system)) != 0, "read system directory for version resources");
    const auto exe = (fs::path(system) / L"cmd.exe").wstring();
    const auto [description, product] = TrayVersionNames(exe);
    Require(!description.empty() && !product.empty() && description == TaskFileDescription(exe), "task and tray version labels for the command processor");
    const auto missing = TrayVersionNames(L"");
    Require(missing.first.empty() && missing.second.empty() && TaskFileDescription(L"").empty(), "missing version resource has no labels");
}

void CheckTaskPins()
{
    // 只使用消息窗口接收任务模型的通知，不显示测试界面。
    const std::unique_ptr<std::remove_pointer_t<HWND>, decltype(&DestroyWindow)> host(
        CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr), DestroyWindow);
    Require(bool(host), "create message-only task host");
    TaskModel model(host.get(), {});
    PinnedApp pin;
    pin.aumid = L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App";
    model.SetPins({pin});
    const auto items = model.Snapshot();
    Require(!items.empty() && items.front().pinned && !items.front().name.empty() && _wcsicmp(items.front().key.c_str(), pin.aumid.c_str()) == 0,
            "AUMID-only pin has a name before asynchronous lookup");
    pin.multipleWindows = !items.front().multipleWindows;
    model.SetPins({pin});
    const auto changed = model.Snapshot();
    Require(!changed.empty() && changed.front().pinned && changed.front().multipleWindows == *pin.multipleWindows && changed.front() != items.front(),
            "changing the multiple-window preference changes the task snapshot");
}

void CheckPendingRestores()
{
    const HWND a = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001)), b = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1002)),
               c = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1003));
    std::vector<PendingRestore> pending{{a, 2000}, {b, 2000}, {c, 3000}};
    auto ready = TakeRestored(pending, 1000, [&](HWND h) { return h == a ? WindowShow::Shown : h == b ? WindowShow::Gone : WindowShow::Minimized; });
    Require(ready.size() == 1 && ready[0] == a && pending.size() == 1 && pending[0].window == c, "a restored window is taken, a gone one dropped");
    ready = TakeRestored(pending, 3000, [](HWND) { return WindowShow::Minimized; });
    Require(ready.empty() && pending.empty(), "a window still minimized at its deadline is dropped, not activated");
}

void CheckHiddenMainWindow()
{
    Require(PickHiddenMainWindow({}) == -1, "no hidden window, none picked");
    Require(PickHiddenMainWindow({{{0, 0, 1200, 800}, WS_OVERLAPPEDWINDOW, 0, true},
                                  {{0, 0, 1200, 800}, WS_OVERLAPPEDWINDOW, WS_EX_TOOLWINDOW, false},
                                  {{100, 100, 299, 300}, WS_OVERLAPPEDWINDOW, 0, false},
                                  {{100, 100, 400, 249}, WS_OVERLAPPEDWINDOW, 0, false}}) == -1,
            "owned, tool and small windows are never the main one");
    Require(PickHiddenMainWindow({{{0, 0, 1920, 1080}, WS_POPUP, 0, false},
                                  {{0, 0, 400, 300}, WS_OVERLAPPEDWINDOW, 0, false},
                                  {{152, 152, 2880, 1591}, WS_CAPTION | WS_THICKFRAME, 0, false}}) == 2,
            "the largest captioned window comes before a larger uncaptioned one");
    Require(PickHiddenMainWindow({{{0, 0, 300, 200}, WS_POPUP, 0, false}, {{0, 0, 1280, 800}, WS_POPUP, 0, false}}) == 1,
            "among uncaptioned windows the largest");
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    try {
        if (argc == 3 && std::wstring(argv[1]) == L"--stage-probe") {
            StageProbe(argv[2]);
            return 0;
        }
        if (argc >= 3 && std::wstring(argv[1]) == L"--probe") {
            if (argc > 3) {
                std::vector<std::wstring> arguments{L"--probe", argv[2]};
                for (int i = 4; i < argc; ++i)
                    arguments.emplace_back(argv[i]);
                auto child = Spawn(argv[3], arguments);
            } else {
                Handle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, argv[2]), CloseHandle);
                Require(ready && SetEvent(ready.get()), "signal probe readiness");
            }
            Sleep(INFINITE);
            return 0;
        }
        wchar_t self[32768]{};
        Require(GetModuleFileNameW(nullptr, self, ARRAYSIZE(self)) != 0, "read test executable path");
        if (argc > 1 && std::wstring(argv[1]) == L"--stage-recovery") {
            CheckStageRecovery(self);
            return 0;
        }
        CheckAppVersion();
        CheckTaskPins();
        if (argc > 1 && std::wstring(argv[1]) == L"--task-pins")
            return 0;
        CheckStageRecovery(self);
        CheckSharedFolders();
        CheckTermination(self);
        CheckTaskRules();
        CheckPendingRestores();
        CheckHiddenMainWindow();
        std::cout << "PASS: application termination, taskbar rules, and process isolation\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
