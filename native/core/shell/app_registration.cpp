#include "shell/app_registration.h"

#include "log.h"
#include "settings.h"

#include <windows.h>
#include <shlobj.h>
#include <propkey.h>
#include <propvarutil.h>

#include <winrt/base.h>

namespace atrium {

bool IsRegisteredApplication(const std::wstring& directory)
{
    wchar_t value[32768]{};
    DWORD bytes = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Atrium", L"InstallLocation", RRF_RT_REG_SZ, nullptr,
                        value, &bytes) == ERROR_SUCCESS &&
           _wcsicmp(value, directory.c_str()) == 0;
}

namespace {

std::wstring RegisterInstalledApplication(const std::wstring& directory)
{
    const std::wstring exe = directory + L"\\Atrium.exe";
    constexpr auto kRegistration = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Atrium";
    const std::pair<const wchar_t*, std::wstring> fields[] = {
        {L"DisplayName", L"Atrium Plus"},
        {L"Publisher", L"ErikaAlk"},
        {L"InstallLocation", directory},
        {L"DisplayIcon", L"\"" + exe + L"\",0"},
        {L"UninstallString", L"\"" + exe + L"\" --uninstall"},
        {L"URLInfoAbout", L"https://github.com/ErikaAlk/atrium-plus"},
    };
    auto read = [](HKEY key, const wchar_t* name) {
        wchar_t value[1024]{};
        DWORD bytes = sizeof(value);
        return key && RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, value, &bytes) == ERROR_SUCCESS ? std::wstring(value) : std::wstring();
    };
    HKEY key = nullptr;
    bool changed = RegOpenKeyExW(HKEY_CURRENT_USER, kRegistration, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS;
    std::wstring previousDirectory = read(key, L"InstallLocation");
    if (key) {
        for (const auto& [name, value] : fields)
            changed |= read(key, name) != value;
        for (const wchar_t* name : {L"NoModify", L"NoRepair"}) {
            DWORD value = 0, bytes = sizeof(value);
            changed |= RegGetValueW(key, nullptr, name, RRF_RT_REG_DWORD, nullptr, &value, &bytes) != ERROR_SUCCESS || value != 1;
        }
        DWORD bytes = 0;
        changed |= RegQueryValueExW(key, L"DisplayVersion", nullptr, nullptr, nullptr, &bytes) == ERROR_SUCCESS;
        RegCloseKey(key);
        key = nullptr;
    }
    if (changed) {
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegistration, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
            bool ok = true;
            for (const auto& [name, value] : fields)
                ok &= RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), DWORD((value.size() + 1) * sizeof(wchar_t))) ==
                      ERROR_SUCCESS;
            RegDeleteValueW(key, L"DisplayVersion");
            const DWORD one = 1;
            for (const wchar_t* name : {L"NoModify", L"NoRepair"})
                ok &= RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one)) == ERROR_SUCCESS;
            RegCloseKey(key);
            Log(ok ? L"app: registered Atrium in Installed apps (%s)" : L"app: could not write all application information (%s)", directory.c_str());
        } else {
            Log(L"app: could not register Atrium in Installed apps");
        }
    }

    return previousDirectory;
}

bool PreviousTarget(const wchar_t* target, const std::wstring& directory, const std::wstring& previous)
{
    return _wcsicmp(target, (directory + L"\\Atrium.Core.exe").c_str()) == 0 ||
           (!previous.empty() &&
            (_wcsicmp(target, (previous + L"\\Atrium.exe").c_str()) == 0 || _wcsicmp(target, (previous + L"\\Atrium.Core.exe").c_str()) == 0));
}

// 只迁移本次安装的旧快捷方式。每次读取使用独立对象，避免把其他快捷方式的参数带到新文件。
bool MigrateShortcut(const std::wstring& oldPath, const std::wstring& shortcut, const std::wstring& directory, const std::wstring& previous)
{
    const DWORD attributes = GetFileAttributesW(oldPath.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        return false;
    winrt::com_ptr<IShellLinkW> link;
    wchar_t target[MAX_PATH]{};
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put()))) ||
        FAILED(link.as<IPersistFile>()->Load(oldPath.c_str(), STGM_READ)) || link->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH) != S_OK)
        return false;
    if (_wcsicmp(target, (directory + L"\\Atrium.exe").c_str()) != 0 && !PreviousTarget(target, directory, previous))
        return false;
    if (!MoveFileW(oldPath.c_str(), shortcut.c_str()))
        return false;
    SHChangeNotify(SHCNE_RENAMEITEM, SHCNF_PATHW, oldPath.c_str(), shortcut.c_str());
    return true;
}

HRESULT SaveShortcut(IPersistFile& file, const std::wstring& shortcut, const WIN32_FILE_ATTRIBUTE_DATA* original)
{
    GUID id{};
    wchar_t name[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, ARRAYSIZE(name)))
        return E_FAIL;
    const std::wstring pending = shortcut + name + L".lnk";
    HRESULT hr = file.Save(pending.c_str(), FALSE);
    if (FAILED(hr))
        return hr;
    WIN32_FILE_ATTRIBUTE_DATA current{};
    if (original && (!GetFileAttributesExW(shortcut.c_str(), GetFileExInfoStandard, &current) || current.dwFileAttributes != original->dwFileAttributes ||
                     current.nFileSizeLow != original->nFileSizeLow || current.nFileSizeHigh != original->nFileSizeHigh ||
                     CompareFileTime(&current.ftLastWriteTime, &original->ftLastWriteTime) != 0)) {
        hr = HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
    } else if (!MoveFileExW(pending.c_str(), shortcut.c_str(), original ? MOVEFILE_REPLACE_EXISTING : 0)) {
        hr = HRESULT_FROM_WIN32(GetLastError());
    } else {
        SHChangeNotify(original ? SHCNE_UPDATEITEM : SHCNE_CREATE, SHCNF_PATHW, shortcut.c_str(), nullptr);
        return S_OK;
    }
    DeleteFileW(pending.c_str());
    return hr;
}

HRESULT SetShortcutId(IShellLinkW& link)
{
    winrt::com_ptr<IPropertyStore> properties;
    HRESULT hr = link.QueryInterface(IID_PPV_ARGS(properties.put()));
    if (FAILED(hr))
        return hr;
    PROPVARIANT id{};
    hr = InitPropVariantFromString(kAppId, &id);
    if (SUCCEEDED(hr))
        hr = properties->SetValue(PKEY_AppUserModel_ID, id);
    PropVariantClear(&id);
    if (SUCCEEDED(hr))
        hr = properties->Commit();
    return hr;
}

HRESULT WriteShortcut(const std::wstring& shortcut, const std::wstring& directory, const std::wstring& previousDirectory)
{
    WIN32_FILE_ATTRIBUTE_DATA original{};
    const bool existing = GetFileAttributesExW(shortcut.c_str(), GetFileExInfoStandard, &original) != FALSE;
    if (!existing && GetLastError() != ERROR_FILE_NOT_FOUND)
        return HRESULT_FROM_WIN32(GetLastError());
    if (existing && (original.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY)))
        return S_FALSE;
    const std::wstring exe = directory + L"\\Atrium.exe";
    winrt::com_ptr<IShellLinkW> link;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put()));
    if (FAILED(hr))
        return hr;
    auto file = link.as<IPersistFile>();
    wchar_t oldTarget[MAX_PATH]{}, workingDirectory[MAX_PATH]{}, iconPath[MAX_PATH]{};
    int iconIndex = 0;
    if (existing) {
        hr = file->Load(shortcut.c_str(), STGM_READWRITE);
        if (FAILED(hr))
            return hr;
        if (link->GetPath(oldTarget, MAX_PATH, nullptr, SLGP_RAWPATH) != S_OK || _wcsicmp(oldTarget, exe.c_str()) == 0 ||
            !PreviousTarget(oldTarget, directory, previousDirectory))
            return S_FALSE;
        link->GetWorkingDirectory(workingDirectory, MAX_PATH);
        link->GetIconLocation(iconPath, MAX_PATH, &iconIndex);
    }
    hr = link->SetPath(exe.c_str());
    if (SUCCEEDED(hr) && (!existing || !*workingDirectory || _wcsicmp(workingDirectory, previousDirectory.c_str()) == 0))
        hr = link->SetWorkingDirectory(directory.c_str());
    if (SUCCEEDED(hr) && (!existing || !*iconPath || _wcsicmp(iconPath, oldTarget) == 0))
        hr = link->SetIconLocation(exe.c_str(), existing ? iconIndex : 0);
    if (SUCCEEDED(hr))
        hr = SetShortcutId(*link.get());
    return FAILED(hr) ? hr : SaveShortcut(*file.get(), shortcut, existing ? &original : nullptr);
}

} // namespace

void RegisterStartShortcut(const std::wstring& programs, const std::wstring& directory, const std::wstring& previousDirectory)
{
    if (programs.empty() || directory.empty())
        return;
    const std::wstring shortcut = programs + L"\\Atrium Plus.lnk";
    if (GetFileAttributesW(shortcut.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND &&
        !MigrateShortcut(programs + L"\\Atrium.lnk", shortcut, directory, previousDirectory))
        MigrateShortcut(programs + L"\\Atrium.Core.lnk", shortcut, directory, previousDirectory);
    if (const auto hr = WriteShortcut(shortcut, directory, previousDirectory); FAILED(hr))
        Log(L"app: could not register the start menu shortcut (0x%08X)", unsigned(hr));
}

void RegisterApplication(const std::wstring& directory)
{
    if (IsDevelopmentBuild() || directory.empty() || GetFileAttributesW((directory + L"\\Uninstall.ps1").c_str()) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW((directory + L"\\Settings\\Atrium.Settings.exe").c_str()) == INVALID_FILE_ATTRIBUTES)
        return;
    const auto previous = RegisterInstalledApplication(directory);
    PWSTR programs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, KF_FLAG_DEFAULT, nullptr, &programs)))
        RegisterStartShortcut(programs, directory, previous);
    CoTaskMemFree(programs);
}

} // namespace atrium
