// 台前调度存档中的窗口身份校验和最近分组恢复。
#pragma once

#include "shell/task_model.h"

#include <combaseapi.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <cmath>
#include <type_traits>
#include <unordered_set>

namespace atrium {

inline uint64_t StageWindowOwner(HWND window)
{
    DWORD pid = 0;
    const DWORD thread = GetWindowThreadProcessId(window, &pid);
    return thread ? (uint64_t(pid) << 32) | thread : 0;
}

inline std::wstring StageWindowKey(const std::wstring& app, HWND h)
{
    wchar_t hex[24];
    swprintf_s(hex, L"|%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(h)));
    return app + hex;
}

struct StageWindowRecord {
    HWND window;
    std::wstring key;
    uint64_t owner;
    DWORD token;
    std::wstring savedKey;

    bool MatchesGroupKey(const std::wstring& entry) const
    {
        if (entry == savedKey || entry == key)
            return true;
        return !token && StageWindowKey(entry, window) == key;
    }
};

// 同一线程也会复用 HWND。属性随原窗口销毁，进程重启后仍可核实原窗口。
inline constexpr wchar_t kStageProperty[] = L"Atrium.Stage.ParkedWindow";

inline uintptr_t StageWindowToken(HWND h) { return reinterpret_cast<uintptr_t>(GetPropW(h, kStageProperty)); }

struct RemoveStageToken {
    DWORD token = 0;
    void operator()(HWND h) const
    {
        if (StageWindowToken(h) == token)
            RemovePropW(h, kStageProperty);
    }
};

using StageMarker = std::unique_ptr<std::remove_pointer_t<HWND>, RemoveStageToken>;

inline StageMarker MarkStageWindow(HWND h, DWORD existing = 0)
{
    if (existing)
        return StageMarker(h, RemoveStageToken{existing});
    GUID id{};
    if (FAILED(CoCreateGuid(&id)))
        return {};
    const DWORD token = id.Data1 | 1u;
    if (!SetPropW(h, kStageProperty, reinterpret_cast<HANDLE>(uintptr_t(token))))
        return {};
    return StageMarker(h, RemoveStageToken{token});
}

inline winrt::Windows::Data::Json::JsonObject WriteStageWindow(HWND h, const std::wstring& key, uint64_t owner, DWORD token)
{
    namespace json = winrt::Windows::Data::Json;
    json::JsonObject o;
    o.SetNamedValue(L"hwnd", json::JsonValue::CreateNumberValue(double(reinterpret_cast<uintptr_t>(h))));
    o.SetNamedValue(L"key", json::JsonValue::CreateStringValue(key));
    o.SetNamedValue(L"pid", json::JsonValue::CreateNumberValue(DWORD(owner >> 32)));
    o.SetNamedValue(L"tid", json::JsonValue::CreateNumberValue(DWORD(owner)));
    o.SetNamedValue(L"token", json::JsonValue::CreateNumberValue(token));
    return o;
}

inline std::optional<StageWindowRecord> ReadStageWindow(const winrt::Windows::Data::Json::JsonObject& o, const std::vector<TaskItem>& tasks)
{
    using winrt::Windows::Data::Json::JsonValueType;
    if (!o.HasKey(L"key") || o.GetNamedValue(L"key").ValueType() != JsonValueType::String)
        return {};
    auto number = [&o](const wchar_t* field) {
        if (!o.HasKey(field))
            return 0.0;
        const auto v = o.GetNamedValue(field);
        return v.ValueType() == JsonValueType::Number ? v.GetNumber() : 0.0;
    };
    const double value = number(L"hwnd");
    constexpr double kMaxHandle = sizeof(uintptr_t) == 8 ? 9007199254740991.0 : double(UINT32_MAX);
    if (value <= 0 || value > kMaxHandle || value != std::trunc(value))
        return {};
    HWND h = reinterpret_cast<HWND>(uintptr_t(value));
    const uint64_t owner = StageWindowOwner(h);
    if (!owner || !IsWindowVisible(h) || !IsIconic(h))
        return {};
    const bool legacy = !o.HasKey(L"pid") && !o.HasKey(L"tid") && !o.HasKey(L"token");
    const uintptr_t token = legacy ? 0 : StageWindowToken(h);
    if (!legacy &&
        (!token || token > UINT32_MAX || number(L"token") != double(token) || number(L"pid") != DWORD(owner >> 32) || number(L"tid") != DWORD(owner)))
        return {};
    const std::wstring key(o.GetNamedString(L"key"));
    const auto separator = key.rfind(L'|');
    if (key.empty() || (!legacy && (separator == std::wstring::npos || separator == 0 || key != StageWindowKey(key.substr(0, separator), h))))
        return {};
    // 固定项可按可执行文件匹配并改变分组。已核实窗口身份时，使用当前分组，旧标识只用于找回卡片。
    for (const auto& task : tasks) {
        if (std::ranges::find(task.windows, h) == task.windows.end())
            continue;
        auto full = StageWindowKey(task.key, h);
        if (task.key.empty() || (legacy && (task.key.starts_with(L"hwnd:") || (key != full && key != task.key))))
            return {};
        return StageWindowRecord{h, std::move(full), owner, DWORD(token), key};
    }
    // 其他虚拟桌面的窗口可能被任务模型排除。仅允许已核实进程、线程和窗口属性的记录。
    if (!legacy)
        return StageWindowRecord{h, key, owner, DWORD(token), key};
    return {};
}

inline std::vector<std::vector<std::wstring>> ReadStageGroups(const winrt::Windows::Data::Json::JsonObject& root, const std::vector<StageWindowRecord>& records)
{
    using winrt::Windows::Data::Json::JsonValueType;
    std::vector<std::vector<std::wstring>> groups;
    std::unordered_set<HWND> placed;
    if (root.HasKey(L"sets") && root.GetNamedValue(L"sets").ValueType() == JsonValueType::Array) {
        for (const auto& group : root.GetNamedArray(L"sets")) {
            if (group.ValueType() != JsonValueType::Array)
                continue;
            std::vector<std::wstring> keys;
            for (const auto& entry : group.GetArray()) {
                if (entry.ValueType() != JsonValueType::String)
                    continue;
                const std::wstring key(entry.GetString());
                for (const auto& r : records) {
                    // 旧版还会按应用保存一整组窗口，每个窗口单独恢复为一张卡片。
                    if (!r.MatchesGroupKey(key) || !placed.insert(r.window).second)
                        continue;
                    if (r.token)
                        keys.push_back(r.key);
                    else
                        groups.push_back({r.key});
                }
            }
            if (!keys.empty())
                groups.push_back(std::move(keys));
        }
    }
    for (const auto& r : records)
        if (!placed.contains(r.window))
            groups.push_back({r.key});
    return groups;
}

} // namespace atrium
