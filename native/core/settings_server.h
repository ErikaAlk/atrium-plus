// Named-pipe endpoint for Atrium.Settings (docs/SETTINGS-PROTOCOL.md).
// One client at a time; previews only change memory, commit writes the file,
// and a client that disconnects without committing has its preview reverted.
#pragma once

#include "host_messages.h"
#include "settings_document.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace atrium {

std::wstring SettingsPipeName();

class SettingsServer {
public:
    SettingsServer(HWND host, const SettingsDocument& initial, std::wstring pipeName = {}, std::wstring settingsPath = {});
    ~SettingsServer();
    SettingsServer(const SettingsServer&) = delete;
    SettingsServer& operator=(const SettingsServer&) = delete;

    Settings Current();
    bool Ready() const { return ready_.load(); }
    // A change made by the core itself (e.g. pinning from the bar's menu):
    // applied to the saved settings and to the current preview, then written.
    bool Modify(const std::function<void(Settings&)>& change);
    // 同时检查已保存的设置和正在预览的设置。返回 false 时放弃两个副本。
    bool TryModify(const std::function<bool(Settings& saved, Settings& current)>& change);

private:
    bool CommitModification(const std::function<bool(Settings&, Settings&)>& prepare, const std::function<void(Settings&)>& afterSave);
    void Run();
    void Serve(HANDLE pipe);
    std::string Handle(const std::string& request);
    void SetCurrent(const Settings& s);
    bool RefreshFromDisk(const SettingsDocument& file);
    bool Save(const Settings& s, SettingsDocument& file, std::wstring* warning = nullptr, std::wstring* error = nullptr);
    std::wstring EffectiveSettingsPath() const;

    HWND host_;
    std::wstring pipeName_;
    std::wstring settingsPath_;
    std::wstring instanceId_;
    std::wstring savedText_;
    bool fileExisted_;
    // txn_: one change at a time, from reading the settings to writing the
    // file (the pipe's thread and the UI thread's Modify); lock_ guards the fields.
    std::mutex txn_, lock_;
    Settings saved_, current_;
    uint64_t revision_ = 1;
    HANDLE quit_;
    std::atomic_bool ready_ = false;
    std::thread thread_;
};

} // namespace atrium
