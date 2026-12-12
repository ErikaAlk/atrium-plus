#include "associations.h"
#include <windows.h>
#include <ktmw32.h>
#include <shlobj.h>
#include <string>
#include <vector>
#include <winrt/base.h>

namespace {
constexpr wchar_t verb[] = L"Atrium.Finder";
struct Key {
    HKEY value = nullptr;
    ~Key() { if (value) RegCloseKey(value); }
};
struct Value {
    DWORD type = REG_NONE;
    std::vector<BYTE> bytes;
    bool Equals(const std::wstring& s) const {
        return type == REG_SZ && bytes.size() == (s.size()+1)*sizeof(wchar_t) &&
               !memcmp(bytes.data(), s.c_str(), bytes.size());
    }
};
LSTATUS Read(HKEY key, const wchar_t* name, Value& v) {
    DWORD size = 0;
    auto result = RegQueryValueExW(key, name, nullptr, &v.type, nullptr, &size);
    if (result != ERROR_SUCCESS) return result;
    v.bytes.resize(size);
    return RegQueryValueExW(key, name, nullptr, &v.type, v.bytes.data(), &size);
}
LSTATUS Write(HKEY key, const wchar_t* name, const std::wstring& s) {
    return RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(s.c_str()), DWORD((s.size()+1)*sizeof(wchar_t)));
}
LSTATUS Change(HANDLE tx, const wchar_t* kind, bool enable, const std::wstring& cmd) {
    const auto path = std::wstring(L"Software\\Classes\\") + kind + L"\\shell";
    Key shell, action, launch;
    auto create = [&](HKEY parent, const wchar_t* name, Key& out) {
        return RegCreateKeyTransactedW(parent, name, 0, nullptr, 0, KEY_READ|KEY_WRITE, nullptr, &out.value, nullptr, tx, nullptr);
    };
    auto result = enable ? create(HKEY_CURRENT_USER, path.c_str(), shell) :
        RegOpenKeyTransactedW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_READ|KEY_WRITE, &shell.value, tx, nullptr);
    if (!enable && result == ERROR_FILE_NOT_FOUND) return 0;
    if (result) return result;
    Value current;
    const auto read = Read(shell.value, nullptr, current);
    if (read && read != ERROR_FILE_NOT_FOUND) return read;
    if (enable) {
        if ((result = create(shell.value, verb, action))) return result;
        if (!current.Equals(verb)) {
            if ((result = RegSetValueExW(action.value, L"Previous", 0, current.type, current.bytes.data(), DWORD(current.bytes.size())))) return result;
            if ((result = Write(action.value, L"HadPrevious", read ? L"0" : L"1"))) return result;
        }
        if ((result = Write(action.value, nullptr, L"使用 Atrium Plus 访达打开"))) return result;
        if ((result = create(action.value, L"command", launch))) return result;
        if ((result = Write(launch.value, nullptr, cmd))) return result;
        return Write(shell.value, nullptr, verb);
    }
    result = RegOpenKeyTransactedW(shell.value, verb, 0, KEY_READ|KEY_WRITE, &action.value, tx, nullptr);
    if (result == ERROR_FILE_NOT_FOUND) return 0;
    if (result) return result;
    if ((result = RegOpenKeyTransactedW(action.value, L"command", 0, KEY_READ, &launch.value, tx, nullptr))) return result;
    Value command;
    if ((result = Read(launch.value, nullptr, command))) return result;
    if (!command.Equals(cmd)) return 0;
    if (current.Equals(verb)) {
        Value saved, had;
        if ((result = Read(action.value, L"Previous", saved)) || (result = Read(action.value, L"HadPrevious", had))) return result;
        if (had.Equals(L"1")) result = RegSetValueExW(shell.value, nullptr, 0, saved.type, saved.bytes.data(), DWORD(saved.bytes.size()));
        else if (had.Equals(L"0")) result = RegDeleteValueW(shell.value, nullptr);
        else return ERROR_INVALID_DATA;
        if (result) return result;
    }
    if ((result = RegDeleteKeyTransactedW(action.value, L"command", 0, 0, tx, nullptr))) return result;
    return RegDeleteKeyTransactedW(shell.value, verb, 0, 0, tx, nullptr);
}
}
int FinderAssociation(bool enable, bool verifyOnly) {
    wchar_t exe[32768]{};
    if (!GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe))) return GetLastError();
    const std::wstring command = L"\"" + std::wstring(exe) + L"\" \"%1\"";
    winrt::handle tx{CreateTransaction(nullptr, nullptr, 0, 0, 0, 0, nullptr)};
    if (!tx) return GetLastError();
    for (const auto kind : {L"Directory", L"Drive"}) {
        auto result = Change(tx.get(), kind, enable, command);
        if (result) return result;
    }
    // 保存设置前使用同一套注册表操作核实能否恢复原关联，不提交预检事务。
    if (verifyOnly) return RollbackTransaction(tx.get()) ? ERROR_SUCCESS : GetLastError();
    if (!CommitTransaction(tx.get())) return GetLastError();
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return 0;
}
