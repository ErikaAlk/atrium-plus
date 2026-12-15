#include "settings_server.h"

#include "localization.h"
#include "log.h"
#include "shell/logon_task.h"
#include "ui/desktop_widgets.h"

#include <sddl.h>

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>

namespace json = winrt::Windows::Data::Json;

namespace atrium {

namespace {

constexpr int kProtocol = 1;
constexpr DWORD kBuffer = 64 * 1024;

std::wstring Widen(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string Reply(const wchar_t* op, const wchar_t* message = nullptr)
{
    json::JsonObject o;
    o.SetNamedValue(L"op", json::JsonValue::CreateStringValue(op));
    if (message)
        o.SetNamedValue(L"message", json::JsonValue::CreateStringValue(message));
    return Narrow(std::wstring(o.Stringify()));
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

std::wstring CurrentUserSid()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return {};
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::string buffer(size, '\0');
    wchar_t* sidText = nullptr;
    std::wstring result;
    if (size && GetTokenInformation(token, TokenUser, buffer.data(), size, &size) &&
        ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER*>(buffer.data())->User.Sid, &sidText)) {
        result = sidText;
        LocalFree(sidText);
    }
    CloseHandle(token);
    return result;
}

struct PipeSecurity {
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};

    PipeSecurity()
    {
        const std::wstring sid = CurrentUserSid();
        if (sid.empty()) {
            Log(L"pipe: could not resolve user SID for DACL (%lu), using default security", GetLastError());
            return;
        }
        const std::wstring sddl = L"D:P(A;;GA;;;" + sid + L")(A;;GA;;;SY)(A;;GA;;;BA)";
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
            Log(L"pipe: ConvertStringSecurityDescriptorToSecurityDescriptorW failed (%lu), using default security", GetLastError());
            sd = nullptr;
            return;
        }
        sa.lpSecurityDescriptor = sd;
    }

    ~PipeSecurity()
    {
        if (sd)
            LocalFree(sd);
    }

    PipeSecurity(const PipeSecurity&) = delete;
    PipeSecurity& operator=(const PipeSecurity&) = delete;

    SECURITY_ATTRIBUTES* Get() { return sd ? &sa : nullptr; }
};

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
    return Narrow(std::wstring(r.Stringify()));
}

// Waits for an overlapped operation or the quit event. False on quit or error.
bool Wait(HANDLE pipe, OVERLAPPED& ov, HANDLE quit, DWORD& bytes, DWORD& error)
{
    HANDLE hs[] = {ov.hEvent, quit};
    if (WaitForMultipleObjects(2, hs, FALSE, INFINITE) != WAIT_OBJECT_0) {
        CancelIoEx(pipe, &ov);
        GetOverlappedResult(pipe, &ov, &bytes, TRUE);
        error = ERROR_OPERATION_ABORTED;
        return false;
    }
    error = GetOverlappedResult(pipe, &ov, &bytes, FALSE) ? ERROR_SUCCESS : GetLastError();
    return error == ERROR_SUCCESS || error == ERROR_MORE_DATA;
}

} // namespace

std::wstring SettingsPipeName()
{
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    return L"\\\\.\\pipe\\Atrium.Core." + std::to_wstring(session);
}

SettingsServer::SettingsServer(HWND host, const SettingsDocument& initial, std::wstring pipeName, std::wstring settingsPath)
    : host_(host),
      pipeName_(pipeName.empty() ? SettingsPipeName() : std::move(pipeName)),
      settingsPath_(std::move(settingsPath)),
      instanceId_(MakeInstanceId()),
      savedText_(initial.text),
      fileExisted_(initial.state != SettingsFileState::Missing),
      saved_(initial.settings),
      current_(initial.settings),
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

bool SettingsServer::RefreshFromDisk(const SettingsDocument& file)
{
    // 编辑器可能先清空文件再移走，只有从未见过文件时才能首次创建。
    if (file.state != SettingsFileState::Missing)
        fileExisted_ = true;
    if (file.text == savedText_ || file.state != SettingsFileState::Valid)
        return false;
    // 只将预览期间主动修改的字段合并到新文件，部分提交仍然以最新设置为准。
    savedText_ = file.text;
    {
        std::lock_guard g(lock_);
        auto next = file.settings;
        if (!next.pins)
            next.pins = saved_.pins;
        const auto previous = saved_.ToJson();
        if (next.ToJson() == previous)
            return false;
        current_ = MergePreview(previous, current_, next);
        saved_ = std::move(next);
        ++revision_;
    }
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
    if (settingsPath_.empty() && startupChanged && !SetStartOnLogin(s.startOnLogin)) {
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
    {
        std::lock_guard g(lock_);
        saved_ = std::move(saved);
        current_ = std::move(current);
        ++revision_;
    }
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
    PipeSecurity security;
    bool readyNotified = false;
    while (WaitForSingleObject(quit_, 0) == WAIT_TIMEOUT) {
        // First instance only: another process cannot pre-create our pipe name.
        HANDLE pipe =
            CreateNamedPipeW(pipeName_.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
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
        Serve(pipe);
        CloseHandle(pipe);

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
    winrt::uninit_apartment();
}

void SettingsServer::Serve(HANDLE pipe)
{
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD bytes = 0, error = 0;
    if (!ConnectNamedPipe(pipe, &ov)) {
        error = GetLastError();
        if (error == ERROR_IO_PENDING && !Wait(pipe, ov, quit_, bytes, error)) {
            CloseHandle(ov.hEvent);
            return;
        }
        if (error != ERROR_IO_PENDING && error != ERROR_PIPE_CONNECTED && error != ERROR_SUCCESS) {
            CloseHandle(ov.hEvent);
            return;
        }
    }
    std::string buffer(kBuffer, '\0');
    for (;;) {
        std::string message;
        do {
            ResetEvent(ov.hEvent);
            bytes = 0;
            if (!ReadFile(pipe, buffer.data(), kBuffer, &bytes, &ov)) {
                error = GetLastError();
                if (error == ERROR_IO_PENDING) {
                    if (!Wait(pipe, ov, quit_, bytes, error))
                        goto done;
                } else if (error != ERROR_MORE_DATA) {
                    goto done; // client gone
                }
            } else {
                error = ERROR_SUCCESS;
            }
            message.append(buffer.data(), bytes);
        } while (error == ERROR_MORE_DATA && message.size() < 1024 * 1024);
        if (error == ERROR_MORE_DATA) {
            Log(L"pipe: request exceeded 1 MB, disconnecting");
            goto done;
        }

        std::string reply = Handle(message);
        ResetEvent(ov.hEvent);
        if (!WriteFile(pipe, reply.data(), DWORD(reply.size()), &bytes, &ov)) {
            error = GetLastError();
            if (error != ERROR_IO_PENDING || !Wait(pipe, ov, quit_, bytes, error))
                break;
        }
    }
done:
    DisconnectNamedPipe(pipe);
    CloseHandle(ov.hEvent);
}

std::string SettingsServer::Handle(const std::string& request)
{
    json::JsonObject o{nullptr};
    if (!json::JsonObject::TryParse(Widen(request), o) || !o.HasKey(L"op"))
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
        r.SetNamedValue(L"saved", json::JsonObject::Parse(saved.ToJson()));
        r.SetNamedValue(L"current", json::JsonObject::Parse(current.ToJson()));
        r.SetNamedValue(L"path", json::JsonValue::CreateStringValue(EffectiveSettingsPath()));
        r.SetNamedValue(L"fileExisted", json::JsonValue::CreateBooleanValue(fileExisted_));
        return Narrow(std::wstring(r.Stringify()));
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
            {
                std::lock_guard g(lock_);
                saved_ = next;
                nextRevision = ++revision_;
            }
            SetCurrent(next);
            json::JsonObject reply;
            reply.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"ok"));
            reply.SetNamedValue(L"instanceId", json::JsonValue::CreateStringValue(instanceId_));
            reply.SetNamedValue(L"revision", json::JsonValue::CreateNumberValue(double(nextRevision)));
            if (!warning.empty())
                reply.SetNamedValue(L"warning", json::JsonValue::CreateStringValue(warning));
            return Narrow(std::wstring(reply.Stringify()));
        } // lock released before SetCurrent takes it again
        SetCurrent(next);
        return Reply(L"ok");
    }
    return Reply(L"error", L"unknown op");
}

} // namespace atrium
