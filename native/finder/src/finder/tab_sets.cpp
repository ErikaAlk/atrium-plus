#include "tab_sets.h"
#include <shobjidl.h>
#include <wrl/client.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <filesystem>
#include <fstream>
#include <cmath>

namespace {
using namespace winrt::Windows::Data::Json;
std::wstring PickFile(HWND owner, bool save) {
    Microsoft::WRL::ComPtr<IFileDialog> dialog;
    HRESULT hr = CoCreateInstance(save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr,
        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
    if (FAILED(hr)) return {};
    COMDLG_FILTERSPEC filter{L"访达标签页组合", L"*.atriumtabs"};
    dialog->SetFileTypes(1, &filter);
    dialog->SetDefaultExtension(L"atriumtabs");
    dialog->SetTitle(save ? L"保存标签页组合" : L"打开标签页组合");
    if (FAILED(dialog->Show(owner))) return {};
    Microsoft::WRL::ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(&item))) return {};
    PWSTR name = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) return {};
    std::wstring path = name;
    CoTaskMemFree(name);
    return path;
}
bool Fail(HWND owner, const wchar_t* message) {
    MessageBoxW(owner, message, L"标签页组合", MB_OK | MB_ICONERROR);
    return false;
}
bool Integer(const JsonObject& object, const wchar_t* key, int low, int high, int& value) {
    double raw = object.GetNamedNumber(key, static_cast<double>(low - 1));
    if (!std::isfinite(raw) || raw != std::trunc(raw) || raw < low || raw > high) return false;
    value = static_cast<int>(raw);
    return true;
}
}

bool SaveTabSet(HWND owner, const std::vector<SavedTab>& tabs, int active) {
    auto path = PickFile(owner, true);
    if (path.empty()) return false;
    JsonObject root;
    JsonArray list;
    for (const auto& tab : tabs) {
        JsonObject row;
        row.Insert(L"folder", JsonValue::CreateStringValue(tab.folder));
        row.Insert(L"view", JsonValue::CreateNumberValue(tab.view));
        row.Insert(L"location", JsonValue::CreateNumberValue(tab.location));
        list.Append(row);
    }
    root.Insert(L"tabs", list);
    root.Insert(L"active", JsonValue::CreateNumberValue(active));
    auto data = winrt::to_string(root.Stringify());
    GUID guid;
    if (FAILED(CoCreateGuid(&guid))) return Fail(owner, L"无法创建临时文件。");
    wchar_t suffix[40];
    StringFromGUID2(guid, suffix, ARRAYSIZE(suffix));
    std::wstring temp = path + suffix;
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return Fail(owner, L"无法写入标签页组合。");
    DWORD written = 0;
    bool ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size() && FlushFileBuffers(file);
    CloseHandle(file);
    if (ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileW(temp.c_str());
    return Fail(owner, L"无法保存标签页组合。");
}

bool OpenTabSet(HWND owner, std::vector<SavedTab>& tabs, int& active, int maxLocation) {
    auto path = PickFile(owner, false);
    if (path.empty()) return false;
    std::ifstream input(std::filesystem::path(path), std::ios::binary | std::ios::ate);
    if (!input || input.tellg() <= 0 || input.tellg() > 16 * 1024 * 1024) return Fail(owner, L"标签页组合文件无效。");
    std::string data(static_cast<size_t>(input.tellg()), '\0');
    input.seekg(0);
    if (!input.read(data.data(), data.size())) return Fail(owner, L"无法读取标签页组合。");
    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data.data(), static_cast<int>(data.size()), nullptr, 0);
    if (!chars) return Fail(owner, L"标签页组合文件编码无效。");
    std::wstring json(chars, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data.data(), static_cast<int>(data.size()), json.data(), chars);
    JsonObject root;
    if (!JsonObject::TryParse(json, root)) return Fail(owner, L"标签页组合格式无效。");
    auto list = root.GetNamedArray(L"tabs", nullptr);
    if (!list || !list.Size() || !Integer(root, L"active", 0, list.Size() - 1, active)) return Fail(owner, L"标签页组合缺少有效的活动标签页。");
    for (auto value : list) {
        if (value.ValueType() != JsonValueType::Object) return Fail(owner, L"标签页记录无效。");
        auto row = value.GetObject();
        SavedTab tab{row.GetNamedString(L"folder", L"").c_str()};
        if (!Integer(row, L"view", 0, 3, tab.view) || !Integer(row, L"location", -1, maxLocation, tab.location))
            return Fail(owner, L"标签页的视图或位置无效。");
        if (tab.location == -1) {
            auto attributes = GetFileAttributesW(tab.folder.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY))
                return Fail(owner, (L"无法打开文件夹：" + tab.folder).c_str());
        }
        tabs.push_back(std::move(tab));
    }
    return true;
}
