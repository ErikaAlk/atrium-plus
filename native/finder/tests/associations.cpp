#include "../associations.h"

#include <iostream>

namespace {

constexpr wchar_t kDirectory[] = L"Software\\Classes\\Directory\\shell";
constexpr wchar_t kDrive[] = L"Software\\Classes\\Drive\\shell";
constexpr wchar_t kDriveAction[] = L"Software\\Classes\\Drive\\shell\\Atrium.Finder";
constexpr wchar_t kCommand[] = L"Software\\Classes\\Drive\\shell\\Atrium.Finder\\command";

bool Write(HKEY root, const wchar_t* path, const wchar_t* name, const std::wstring& value, DWORD type = REG_SZ)
{
    return RegSetKeyValueW(root, path, name, type, value.c_str(), DWORD((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

bool HasDefault(HKEY root, const wchar_t* path, const std::wstring& expected)
{
    wchar_t text[32768]{};
    DWORD bytes = sizeof(text);
    return RegGetValueW(root, path, nullptr, RRF_RT_REG_SZ, nullptr, text, &bytes) == ERROR_SUCCESS && text == expected;
}

bool Check(HKEY root)
{
    wchar_t exe[32768]{};
    if (!GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe)))
        return false;
    std::wstring upper(exe);
    CharUpperBuffW(upper.data(), DWORD(upper.size()));
    if (!Write(root, kDirectory, nullptr, L"OpenPrevious") || ChangeFinderAssociations(root, exe, true, false) ||
        !Write(root, kDirectory, nullptr, L"aTRIUM.FINDER") || !Write(root, kDrive, nullptr, L"atrium.finder"))
        return false;
    if (ChangeFinderAssociations(root, upper, false, true) || !HasDefault(root, kDirectory, L"aTRIUM.FINDER") ||
        !HasDefault(root, kDrive, L"atrium.finder"))
        return false;
    if (ChangeFinderAssociations(root, upper, true, false) || !Write(root, kDriveAction, L"HadPrevious", L"unexpected") ||
        ChangeFinderAssociations(root, exe, false, false) != ERROR_INVALID_DATA || !HasDefault(root, kDirectory, L"Atrium.Finder"))
        return false;
    if (!Write(root, kDriveAction, L"HadPrevious", L"1") || !Write(root, kDriveAction, L"Previous", std::wstring(L"part\0tail", 9)) ||
        ChangeFinderAssociations(root, exe, false, true) != ERROR_INVALID_DATA || !HasDefault(root, kDirectory, L"Atrium.Finder"))
        return false;
    if (!Write(root, kDriveAction, L"HadPrevious", L"0") || !Write(root, kCommand, nullptr, std::wstring(L"part\0tail", 9)) ||
        ChangeFinderAssociations(root, exe, false, true) != ERROR_INVALID_DATA || !HasDefault(root, kDirectory, L"Atrium.Finder"))
        return false;
    const std::wstring command = L"\"" + upper + L"\" \"%1\"";
    if (!Write(root, kCommand, nullptr, command, REG_EXPAND_SZ) || ChangeFinderAssociations(root, exe, false, true) != ERROR_INVALID_DATA)
        return false;
    if (!Write(root, kCommand, nullptr, command) || ChangeFinderAssociations(root, exe, false, false))
        return false;
    DWORD bytes = 0;
    return HasDefault(root, kDirectory, L"OpenPrevious") &&
           RegGetValueW(root, kDrive, nullptr, RRF_RT_ANY, nullptr, nullptr, &bytes) == ERROR_FILE_NOT_FOUND &&
           RegGetValueW(root, kCommand, nullptr, RRF_RT_ANY, nullptr, nullptr, &bytes) == ERROR_FILE_NOT_FOUND;
}

} // namespace

int main()
{
    // 在本进程新建的独立注册表项内运行完整事务，不改变系统文件夹关联。
    const auto name = L"Software\\Atrium.Tests.Associations." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    HKEY root = nullptr;
    DWORD disposition = 0;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, name.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &root, &disposition))
        return 1;
    if (disposition != REG_CREATED_NEW_KEY) {
        RegCloseKey(root);
        return 1;
    }
    const bool passed = Check(root);
    const auto children = RegDeleteTreeW(root, nullptr);
    RegCloseKey(root);
    const auto removed = RegDeleteKeyW(HKEY_CURRENT_USER, name.c_str());
    if (!passed || children != ERROR_SUCCESS || removed != ERROR_SUCCESS) {
        std::cerr << "文件夹关联事务或检查目录清理失败。\n";
        return 1;
    }
    return 0;
}
