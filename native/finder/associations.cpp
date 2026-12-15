#include "associations.h"
#include <windows.h>
#include <ktmw32.h>
#include <shlobj.h>
#include <cstring>
#include <optional>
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
    std::optional<std::wstring> Text() const {
        if (type != REG_SZ || bytes.empty() || bytes.size() % sizeof(wchar_t)) return {};
        std::wstring text(bytes.size() / sizeof(wchar_t), L'\0');
        std::memcpy(text.data(), bytes.data(), bytes.size());
        if (text.find(L'\0') != text.size() - 1) return {};
        text.pop_back();
        return text;
    }
    bool Equals(const std::wstring& expected) const {
        const auto value = Text();
        return value && CompareStringOrdinal(value->c_str(), -1, expected.c_str(), -1, TRUE) == CSTR_EQUAL;
    }
};
LSTATUS Read(HKEY key, const wchar_t* name, Value& v) {
    DWORD size = 0;
    auto result = RegQueryValueExW(key, name, nullptr, &v.type, nullptr, &size);
    if (result != ERROR_SUCCESS) return result;
    v.bytes.resize(size);
    result = RegQueryValueExW(key, name, nullptr, &v.type, v.bytes.data(), &size);
    if (result == ERROR_SUCCESS && size != v.bytes.size()) return ERROR_RETRY;
    return result;
}
LSTATUS Write(HKEY key, const wchar_t* name, const std::wstring& s) {
    return RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(s.c_str()), DWORD((s.size()+1)*sizeof(wchar_t)));
}
LSTATUS Change(HKEY root, HANDLE tx, const wchar_t* kind, bool enable, const std::wstring& cmd) {
    const auto path = std::wstring(L"Software\\Classes\\") + kind + L"\\shell";
    Key shell, action, launch;
    auto create = [&](HKEY parent, const wchar_t* name, Key& out) {
        return RegCreateKeyTransactedW(parent, name, 0, nullptr, 0, KEY_READ|KEY_WRITE, nullptr, &out.value, nullptr, tx, nullptr);
    };
    auto result = enable ? create(root, path.c_str(), shell) :
        RegOpenKeyTransactedW(root, path.c_str(), 0, KEY_READ|KEY_WRITE, &shell.value, tx, nullptr);
    if (!enable && result == ERROR_FILE_NOT_FOUND) return 0;
    if (result) return result;
    Value current;
    const auto read = Read(shell.value, nullptr, current);
    if (read && read != ERROR_FILE_NOT_FOUND) return read;
    if (!read && !current.Text()) return ERROR_INVALID_DATA;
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
    if (!command.Text()) return ERROR_INVALID_DATA;
    if (!command.Equals(cmd)) return 0;
    if (current.Equals(verb)) {
        Value saved, had;
        if ((result = Read(action.value, L"Previous", saved)) || (result = Read(action.value, L"HadPrevious", had))) return result;
        if (had.Equals(L"1") && (!saved.Text() || saved.Equals(verb))) return ERROR_INVALID_DATA;
        if (had.Equals(L"1")) result = RegSetValueExW(shell.value, nullptr, 0, saved.type, saved.bytes.data(), DWORD(saved.bytes.size()));
        else if (had.Equals(L"0")) result = RegDeleteValueW(shell.value, nullptr);
        else return ERROR_INVALID_DATA;
        if (result) return result;
    }
    if ((result = RegDeleteKeyTransactedW(action.value, L"command", 0, 0, tx, nullptr))) return result;
    return RegDeleteKeyTransactedW(shell.value, verb, 0, 0, tx, nullptr);
}
}
int ChangeFinderAssociations(HKEY root, const std::wstring& executable, bool enable, bool verifyOnly) {
    const std::wstring command = L"\"" + executable + L"\" \"%1\"";
    winrt::handle tx{CreateTransaction(nullptr, nullptr, 0, 0, 0, 0, nullptr)};
    if (!tx) return GetLastError();
    for (const auto kind : {L"Directory", L"Drive"}) {
        auto result = Change(root, tx.get(), kind, enable, command);
        if (result) return result;
    }
    // 保存设置前使用同一套注册表操作核实能否恢复原关联，不提交预检事务。
    if (verifyOnly) return RollbackTransaction(tx.get()) ? ERROR_SUCCESS : GetLastError();
    return CommitTransaction(tx.get()) ? ERROR_SUCCESS : GetLastError();
}
int FinderAssociation(bool enable, bool verifyOnly) {
    wchar_t exe[32768]{};
    const auto length = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (!length || length == ARRAYSIZE(exe)) return GetLastError();
    const auto result = ChangeFinderAssociations(HKEY_CURRENT_USER, exe, enable, verifyOnly);
    if (result == ERROR_SUCCESS && !verifyOnly) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return result;
}
