#include "settings_server.h"

#include "localization.h"
#include "log.h"
#include "shell/pipe_io.h"
#include "shell/process_integrity.h"
#include "shell/logon_task.h"
#include "ui/desktop_widgets.h"
#include "utf8_util.h"

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>

namespace json = winrt::Windows::Data::Json;

namespace atrium {

namespace {

constexpr int kProtocol = 1;
constexpr DWORD kBuffer = 64 * 1024;
constexpr DWORD kWriteTimeoutMs = 5000;
constexpr size_t kMaxRequestBytes = 1024 * 1024;
constexpr size_t kMaxReplyBytes = 4 * 1024 * 1024;

std::string Reply(const wchar_t* op, const wchar_t* message = nullptr)
{
    json::JsonObject o;
    o.SetNamedValue(L"op", json::JsonValue::CreateStringValue(op));
    if (message)
        o.SetNamedValue(L"message", json::JsonValue::CreateStringValue(message));
    return WideToUtf8(std::wstring(o.Stringify()));
}

Settings MergePreview(const std::wstring& saved, const Settings& preview, const Settings& updated)
{
    const auto edited = preview.ToJson();
    if (edited == saved)
        return updated;
    const auto before = json::JsonObject::Parse(saved);
    json::JsonObject changes;
    for (const auto& item : json::JsonObject::Parse(edited)) {
        const auto key = item.Key();
        if (!before.HasKey(key) || before.GetNamedValue(key).Stringify() != item.Value().Stringify())
            changes.SetNamedValue(key, item.Value());
    }
    Settings merged;
    winrt::check_bool(Settings::FromJson(std::wstring(changes.Stringify()), updated, merged));
    return merged;
}

std::wstring MakeInstanceId()
{
    static std::atomic<uint64_t> seq{1};
    return std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L"-" +
           std::to_wstring(seq.fetch_add(1, std::memory_order_relaxed));
}

bool MatchesExpected(const json::JsonObject& o, const std::wstring& instanceId, uint64_t revision)
{
    if (o.HasKey(L"instanceId")) {
        const auto v = o.GetNamedValue(L"instanceId");
        if (v.ValueType() != json::JsonValueType::String || std::wstring(v.GetString()) != instanceId)
            return false;
    }
    if (o.HasKey(L"expectedRevision")) {
        const auto v = o.GetNamedValue(L"expectedRevision");
        if (v.ValueType() != json::JsonValueType::Number || v.GetNumber() != double(revision))
            return false;
    }
    return true;
}

std::string ConflictReply(const std::wstring& instanceId, uint64_t revision, const Settings& saved, const Settings& current)
{
    json::JsonObject r;
    r.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"conflict"));
    r.SetNamedValue(L"instanceId", json::JsonValue::CreateStringValue(instanceId));
    r.SetNamedValue(L"revision", json::JsonValue::CreateNumberValue(double(revision)));
    r.SetNamedValue(L"saved", json::JsonObject::Parse(saved.ToJson()));
    r.SetNamedValue(L"current", json::JsonObject::Parse(current.ToJson()));
    r.SetNamedValue(L"message", json::JsonValue::CreateStringValue(L"settings changed since last read"));
    return WideToUtf8(std::wstring(r.Stringify()));
}

struct ScopedEvent {
    HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~ScopedEvent()
    {
        if (handle)
            CloseHandle(handle);
    }
    ScopedEvent() = default;
    ScopedEvent(const ScopedEvent&) = delete;
    ScopedEvent& operator=(const ScopedEvent&) = delete;
};

} // namespace

std::wstring SettingsPipeName()
{
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    return L"\\\\.\\pipe\\Atrium.Core." + std::to_wstring(session);
}

SettingsServer::SettingsServer(HWND host, const Settings& saved, std::wstring pipeName, std::wstring settingsPath,
                               std::function<void(bool)> onAutoUpdateCommitted)
    : SettingsServer(
          host,
          [&] {
              auto initial = ReadSettingsDocument(settingsPath.empty() ? SettingsPath() : settingsPath);
              initial.settings = saved;
              return initial;
          }(),
          std::move(pipeName), settingsPath, std::move(onAutoUpdateCommitted))
{
}

SettingsServer::SettingsServer(HWND host, const SettingsDocument& initial, std::wstring pipeName, std::wstring settingsPath,
                               std::function<void(bool)> onAutoUpdateCommitted)
    : host_(host),
      pipeName_(pipeName.empty() ? SettingsPipeName() : std::move(pipeName)),
      settingsPath_(std::move(settingsPath)),
      instanceId_(MakeInstanceId()),
      savedText_(initial.text),
      fileExisted_(initial.state != SettingsFileState::Missing),
      saved_(initial.settings),
      current_(initial.settings),
      onAutoUpdateCommitted_(std::move(onAutoUpdateCommitted)),
      quit_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
{
    thread_ = std::thread([this] { Run(); });
}

SettingsServer::~SettingsServer()
{
    SetEvent(quit_);
    if (thread_.joinable())
        thread_.join();
    CloseHandle(quit_);
}

Settings SettingsServer::Current()
{
    std::lock_guard g(lock_);
    return current_;
}

Settings SettingsServer::Saved()
{
    std::lock_guard g(lock_);
    return saved_;
}

bool SettingsServer::RefreshFromDisk(const SettingsDocument& file)
{
    if (file.state != SettingsFileState::Missing)
        fileExisted_ = true;
    if (file.text == savedText_ || file.state != SettingsFileState::Valid)
        return false;
    savedText_ = file.text;
    auto next = file.settings;
    {
        std::lock_guard g(lock_);
        if (!next.pins)
            next.pins = saved_.pins;
        const auto previous = saved_.ToJson();
        if (next.ToJson() == previous)
            return false;
        current_ = MergePreview(previous, current_, next);
        saved_ = next;
        ++revision_;
    }
    if (onAutoUpdateCommitted_)
        onAutoUpdateCommitted_(next.autoUpdate);
    if (host_)
        PostMessageW(host_, WM_ATRIUM_SETTINGS, 0, 0);
    return true;
}

bool SettingsServer::Save(const Settings& s, SettingsDocument& file, std::wstring* warning, std::wstring* error)
{
    if (warning)
        warning->clear();
    bool startupChanged = false;
    if ((file.state == SettingsFileState::Missing && fileExisted_) || (file.state == SettingsFileState::Corrupt && file.text != savedText_)) {
        if (error)
            *error = Tr(L"Could not read the settings file. The original file was kept. Please try again.");
        return false;
    }
    if (!SaveSettingsDocument(EffectiveSettingsPath(), s, file, error, {}, &startupChanged))
        return false;
    savedText_ = std::move(file.text);
    fileExisted_ = true;
    if (settingsPath_.empty() && startupChanged && !UpdateLogonTask(s.startOnLogin, s.startupMode)) {
        Log(L"settings: settings saved, but Windows startup could not be changed");
        if (warning)
            *warning = Tr(L"Settings were saved, but Windows startup could not be changed. Toggle Start with Windows again, then save.");
    }
    return true;
}

std::wstring SettingsServer::EffectiveSettingsPath() const { return settingsPath_.empty() ? SettingsPath() : settingsPath_; }

bool SettingsServer::Modify(const std::function<void(Settings&)>& change)
{
    return CommitModification(
        [&](Settings& saved, Settings&) {
            change(saved);
            return true;
        },
        change);
}

bool SettingsServer::TryModify(const std::function<bool(Settings&, Settings&)>& change) { return CommitModification(change, {}); }

bool SettingsServer::CommitModification(const std::function<bool(Settings&, Settings&)>& prepare, const std::function<void(Settings&)>& afterSave)
{
    std::lock_guard t(txn_);
    auto file = ReadSettingsDocument(EffectiveSettingsPath());
    RefreshFromDisk(file);
    Settings saved, current;
    {
        std::lock_guard g(lock_);
        saved = saved_;
        current = current_;
    }
    if (!prepare(saved, current))
        return false;
    saved.Clamp();
    if (!Save(saved, file)) {
        Log(L"settings: could not save %s", EffectiveSettingsPath().c_str());
        return false;
    }
    if (afterSave)
        afterSave(current);
    current.Clamp();
    std::function<void(bool)> onAutoUpdateCommitted;
    {
        std::lock_guard g(lock_);
        saved_ = saved;
        current_ = std::move(current);
        ++revision_;
        onAutoUpdateCommitted = onAutoUpdateCommitted_;
    }
    if (onAutoUpdateCommitted)
        onAutoUpdateCommitted(saved.autoUpdate);
    if (host_)
        PostMessageW(host_, WM_ATRIUM_SETTINGS, 0, 0);
    return true;
}

void SettingsServer::SetCurrent(const Settings& s)
{
    {
        std::lock_guard g(lock_);
        current_ = s;
    }
    if (host_)
        PostMessageW(host_, WM_ATRIUM_SETTINGS, 0, 0);
}

void SettingsServer::Run()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    KernelObjectSecurity security = KernelObjectSecurity::CreateSameUserPipe();
    if (!security.Valid()) {
        Log(L"pipe: could not build pipe security descriptor (%lu); failing closed", GetLastError());
        winrt::uninit_apartment();
        return;
    }
    ScopedEvent connectEvent;
    if (!connectEvent.handle) {
        Log(L"pipe: could not create connect event (%lu)", GetLastError());
        winrt::uninit_apartment();
        return;
    }
    bool readyNotified = false;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    while (WaitForSingleObject(quit_, 0) == WAIT_TIMEOUT) {
        if (pipe == INVALID_HANDLE_VALUE) {
            // First instance only: another process cannot pre-create our pipe name.
            pipe = CreateNamedPipeW(pipeName_.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, kBuffer, kBuffer, 0, security.Get());
            if (pipe == INVALID_HANDLE_VALUE) {
                Log(L"pipe: CreateNamedPipe failed (%lu)", GetLastError());
                if (WaitForSingleObject(quit_, 2000) != WAIT_TIMEOUT)
                    break;
                continue;
            }
            ready_ = true;
            if (!readyNotified) {
                readyNotified = true;
                if (host_)
                    PostMessageW(host_, WM_ATRIUM_SERVER_READY, 0, 0);
            }
        }
        OVERLAPPED ov{};
        ov.hEvent = connectEvent.handle;
        const PipeConnectResult conn = ConnectPipeOverlapped(pipe, ov, quit_);
        if (conn == PipeConnectResult::Cancelled)
            break;
        if (conn == PipeConnectResult::ClientClosedEarly)
            continue;
        if (conn == PipeConnectResult::Error) {
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
            continue;
        }
        Serve(pipe);

        // A client that leaves without committing gets its preview reverted.
        std::lock_guard t(txn_);
        Settings saved, current;
        {
            std::lock_guard g(lock_);
            saved = saved_;
            current = current_;
        }
        if (current.ToJson() != saved.ToJson()) {
            Log(L"pipe: client left with an unsaved preview, reverted");
            SetCurrent(saved);
        }
    }
    if (pipe != INVALID_HANDLE_VALUE)
        CloseHandle(pipe);
    winrt::uninit_apartment();
}

void SettingsServer::Serve(HANDLE pipe)
{
    PipeDisconnectGuard disconnect{pipe};
    ScopedEvent event;
    if (!event.handle)
        return;
    OVERLAPPED ov{};
    ov.hEvent = event.handle;

    for (;;) {
        std::string message;
        bool disconnected = false;
        DWORD lastErr = ERROR_SUCCESS;
        if (!ReadPipeMessageOverlappedTimed(pipe, ov, quit_, INFINITE, kBuffer, kMaxRequestBytes, message, disconnected, &lastErr)) {
            if (lastErr == ERROR_INSUFFICIENT_BUFFER)
                Log(L"pipe: request exceeded 1 MB, disconnecting");
            return;
        }

        const std::string reply = Handle(message);
        if (!WritePipeMessageOverlappedTimed(pipe, ov, quit_, kWriteTimeoutMs, kMaxReplyBytes, reply))
            return;
    }
}

void SettingsServer::FinishPick(uint64_t id, std::string reply)
{
    std::lock_guard g(pickLock_);
    if (const auto it = picks_.find(id); it != picks_.end())
        it->second = std::move(reply);
}

// pick-apps and pick-result (no settings change: no txn_); nullopt for any other request.
std::optional<std::string> SettingsServer::HandlePick(const std::wstring& op, const json::JsonObject& o)
{
    if (op == L"pick-apps") {
        // Launchpad opens to choose apps; the answer is asked for with pick-result (a pick takes the user's time).
        if (!host_)
            return Reply(L"error", L"no host window");
        const std::wstring target(o.GetNamedString(L"for", L""));
        const PickPurpose purpose = target == L"stage" ? PickPurpose::Stage : target == L"dock" ? PickPurpose::Dock : PickPurpose::MenuBar;
        uint64_t id = 0;
        {
            std::lock_guard g(pickLock_);
            id = ++pickSeq_;
            while (picks_.size() >= 16)
                picks_.erase(picks_.begin());
            picks_[id] = std::nullopt;
        }
        PostMessageW(host_, WM_ATRIUM_PICK_APPS, WPARAM(id), LPARAM(purpose));
        json::JsonObject r;
        r.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"ok"));
        r.SetNamedValue(L"id", json::JsonValue::CreateNumberValue(double(id)));
        return WideToUtf8(std::wstring(r.Stringify()));
    }
    if (op == L"pick-result") {
        const auto id = uint64_t(o.GetNamedNumber(L"id", 0));
        std::lock_guard g(pickLock_);
        const auto it = picks_.find(id);
        if (it == picks_.end())
            return Reply(L"error", L"unknown pick");
        if (!it->second)
            return Reply(L"pending");
        std::string reply = std::move(*it->second);
        picks_.erase(it);
        return reply;
    }
    return std::nullopt;
}

std::string SettingsServer::Handle(const std::string& request)
{
    json::JsonObject o{nullptr};
    if (!json::JsonObject::TryParse(Utf8ToWide(request), o) || !o.HasKey(L"op"))
        return Reply(L"error", L"malformed request");
    std::wstring op(o.GetNamedString(L"op", L""));

    if (op == L"add-widget") {
        // Not a settings change (no txn_: the UI thread may be waiting for it in Modify).
        if (!host_)
            return Reply(L"error", L"widget unavailable");
        std::wstring kind(o.GetNamedString(L"kind", L"")), size(o.GetNamedString(L"size", L"small"));
        WidgetKind widgetKind;
        WidgetSize widgetSize;
        if (!DesktopWidgets::ParseNames(kind, size, widgetKind, widgetSize))
            return Reply(L"error", L"unknown widget kind");
        DWORD_PTR added = 0;
        if (!SendMessageTimeoutW(host_, WM_ATRIUM_ADD_WIDGET, WPARAM(widgetKind), LPARAM(widgetSize), SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT, 3000, &added))
            return Reply(L"error", L"widget unavailable");
        switch (WidgetAddResult(added)) {
        case WidgetAddResult::Added: return Reply(L"ok");
        case WidgetAddResult::Disabled: return Reply(L"error", L"widgets disabled");
        case WidgetAddResult::NoRoom: return Reply(L"error", L"no room for another widget");
        case WidgetAddResult::Unreadable: return Reply(L"error", L"widget layout unreadable");
        case WidgetAddResult::SaveFailed: return Reply(L"error", L"widget layout not saved");
        default: return Reply(L"error", L"widget unavailable");
        }
    }
    if (std::optional<std::string> reply = HandlePick(op, o))
        return *reply;

    std::lock_guard t(txn_);
    SettingsDocument file;
    bool externalChange = false;
    if (op == L"get" || op == L"commit") {
        file = ReadSettingsDocument(EffectiveSettingsPath());
        externalChange = RefreshFromDisk(file);
    }
    Settings saved, current;
    uint64_t revision = 1;
    {
        std::lock_guard g(lock_);
        saved = saved_;
        current = current_;
        revision = revision_;
    }
    if (op == L"get") {
        json::JsonObject r;
        r.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"state"));
        r.SetNamedValue(L"protocol", json::JsonValue::CreateNumberValue(kProtocol));
        r.SetNamedValue(L"instanceId", json::JsonValue::CreateStringValue(instanceId_));
        r.SetNamedValue(L"revision", json::JsonValue::CreateNumberValue(double(revision)));
        const PrivilegeMode privilegeMode = CurrentPrivilegeMode();
        r.SetNamedValue(L"elevated", json::JsonValue::CreateBooleanValue(IsElevatedProcess()));
        r.SetNamedValue(L"privilegeMode", json::JsonValue::CreateStringValue(PrivilegeModeWireName(privilegeMode)));
        r.SetNamedValue(L"canDeElevate", json::JsonValue::CreateBooleanValue(CanDeElevateToShell(privilegeMode)));
        r.SetNamedValue(L"saved", json::JsonObject::Parse(saved.ToJson()));
        r.SetNamedValue(L"current", json::JsonObject::Parse(current.ToJson()));
        r.SetNamedValue(L"path", json::JsonValue::CreateStringValue(EffectiveSettingsPath()));
        r.SetNamedValue(L"fileExisted", json::JsonValue::CreateBooleanValue(fileExisted_));
        return WideToUtf8(std::wstring(r.Stringify()));
    }
    if (op == L"quit") {
        if (!host_)
            return Reply(L"error", L"no host window");
        PostMessageW(host_, WM_CLOSE, 0, 0);
        return Reply(L"ok");
    }
    if (op == L"cancel") {
        Log(L"pipe: cancel, back to the saved settings");
        SetCurrent(saved);
        return Reply(L"ok");
    }
    if (op == L"preview" || op == L"commit") {
        if (!o.HasKey(L"settings") || o.GetNamedValue(L"settings").ValueType() != json::JsonValueType::Object)
            return Reply(L"error", L"missing settings object");
        Settings next;
        if (!Settings::FromJson(std::wstring(o.GetNamedObject(L"settings").Stringify()), current, next))
            return Reply(L"error", L"invalid settings");
        if (op == L"commit") {
            if (externalChange || !MatchesExpected(o, instanceId_, revision))
                return ConflictReply(instanceId_, revision, saved, current);
            std::wstring warning, error;
            if (!Save(next, file, &warning, &error)) {
                Log(L"pipe: could not save settings (%s)", EffectiveSettingsPath().c_str());
                return Reply(L"error", error.empty() ? L"could not save settings" : error.c_str());
            }
            Log(L"pipe: commit saved");
            uint64_t nextRevision = 0;
            std::function<void(bool)> onAutoUpdateCommitted;
            {
                std::lock_guard g(lock_);
                saved_ = next;
                nextRevision = ++revision_;
                onAutoUpdateCommitted = onAutoUpdateCommitted_;
            }
            if (onAutoUpdateCommitted)
                onAutoUpdateCommitted(next.autoUpdate);
            SetCurrent(next);
            json::JsonObject reply;
            reply.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"ok"));
            reply.SetNamedValue(L"instanceId", json::JsonValue::CreateStringValue(instanceId_));
            reply.SetNamedValue(L"revision", json::JsonValue::CreateNumberValue(double(nextRevision)));
            if (!warning.empty())
                reply.SetNamedValue(L"warning", json::JsonValue::CreateStringValue(warning));
            return WideToUtf8(std::wstring(reply.Stringify()));
        } // lock released before SetCurrent takes it again
        SetCurrent(next);
        return Reply(L"ok");
    }
    return Reply(L"error", L"unknown op");
}

} // namespace atrium
