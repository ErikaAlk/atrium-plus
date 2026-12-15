#include <windows.h>
#include <shlwapi.h>
#include <filesystem>
#include <set>
#include <string>
#include <vector>
#include "search_results.h"

namespace {
namespace fs = std::filesystem;
struct Rename {
    fs::path source, destination;
    finder_trash::Target target;
    bool completed = false;
};
std::wstring Field(HWND dialog, int id) {
    HWND field = GetDlgItem(dialog, id);
    std::wstring value(GetWindowTextLengthW(field) + 1, L'\0');
    value.resize(GetWindowTextW(field, value.data(), static_cast<int>(value.size())));
    return value;
}
bool ValidName(const std::wstring& name) {
    if (name.empty() || name.back() == L'.' || name.back() == L' ' ||
        name.find_first_of(L"<>:\"/\\|?*") != std::wstring::npos ||
        name.find_first_of(L"\r\n\t") != std::wstring::npos) return false;
    wchar_t device[1024];
    return !QueryDosDeviceW(name.substr(0, name.find(L'.')).c_str(), device, ARRAYSIZE(device)) &&
           GetLastError() == ERROR_FILE_NOT_FOUND;
}
void Preview(HWND dialog, std::vector<Rename>& rows) {
    HWND list = GetDlgItem(dialog, 107);
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    auto find = Field(dialog, 101), replace = Field(dialog, 102);
    auto prefix = Field(dialog, 103), suffix = Field(dialog, 104);
    bool numbered = IsDlgButtonChecked(dialog, 105) == BST_CHECKED;
    int letterCase = static_cast<int>(SendDlgItemMessageW(dialog, 106, CB_GETCURSEL, 0, 0));
    bool valid = true, changed = false;
    std::set<std::wstring> targets;
    for (size_t i = 0; i < rows.size(); ++i) {
        auto& row = rows[i];
        std::wstring original = row.source.filename().wstring(), label = original;
        if (!row.completed) {
            DWORD attributes = GetFileAttributesW(row.source.c_str());
            bool directory = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
            std::wstring stem = directory ? original : row.source.stem().wstring();
            if (!find.empty()) {
                size_t pos = 0;
                while ((pos = stem.find(find, pos)) != std::wstring::npos) {
                    stem.replace(pos, find.size(), replace);
                    pos += replace.size();
                }
            }
            if (letterCase == 1) CharLowerBuffW(stem.data(), static_cast<DWORD>(stem.size()));
            if (letterCase == 2) CharUpperBuffW(stem.data(), static_cast<DWORD>(stem.size()));
            auto name = prefix + stem + suffix;
            if (numbered) name += L"-" + std::to_wstring(i + 1);
            if (!directory) name += row.source.extension().wstring();
            row.destination = row.source.parent_path() / name;
            auto key = row.destination.wstring();
            CharUpperBuffW(key.data(), static_cast<DWORD>(key.size()));
            if (!ValidName(name) || attributes == INVALID_FILE_ATTRIBUTES || !targets.insert(key).second ||
                (_wcsicmp(original.c_str(), name.c_str()) && GetFileAttributesW(row.destination.c_str()) != INVALID_FILE_ATTRIBUTES)) {
                valid = false;
                label += L"  →  " + name + L"（名称冲突或无效）";
            } else label += L"  →  " + name;
            changed |= original != name;
        } else label += L"（已完成）";
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, nullptr, TRUE);
    EnableWindow(GetDlgItem(dialog, IDOK), valid && changed);
}
INT_PTR CALLBACK Dialog(HWND dialog, UINT message, WPARAM wp, LPARAM lp) {
    auto* rows = reinterpret_cast<std::vector<Rename>*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        rows = reinterpret_cast<std::vector<Rename>*>(lp);
        SetWindowLongPtrW(dialog, DWLP_USER, lp);
        for (auto label : {L"保持原样", L"转为小写", L"转为大写"})
            SendDlgItemMessageW(dialog, 106, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        SendDlgItemMessageW(dialog, 106, CB_SETCURSEL, 0, 0);
        Preview(dialog, *rows);
        return TRUE;
    }
    if (message != WM_COMMAND || !rows) return FALSE;
    int id = LOWORD(wp);
    if (id == IDCANCEL) { EndDialog(dialog, IDCANCEL); return TRUE; }
    if (id == IDOK) {
        for (auto& row : *rows) {
            if (row.completed || row.source == row.destination) continue;
            if (auto error = row.target.Rename(row.source.native(), row.destination.native())) {
                auto detail = row.source.wstring() + L"\nWindows 错误代码 " + std::to_wstring(error);
                if (error == ERROR_FILE_INVALID) detail = row.source.wstring() + L"\n所选项目已更换，请重新选择。";
                MessageBoxW(dialog, detail.c_str(), L"重命名失败", MB_ICONERROR);
                Preview(dialog, *rows);
                return TRUE;
            }
            row.source = row.destination;
            row.completed = true;
        }
        EndDialog(dialog, IDOK);
        return TRUE;
    }
    if (HIWORD(wp) == EN_CHANGE || HIWORD(wp) == CBN_SELCHANGE || id == 105) Preview(dialog, *rows);
    return TRUE;
}
}

std::vector<finder_trash::RenamedItem> BatchRename(HWND owner, const search::Selection& selected) {
    const auto& paths = selected.paths;
    if (!finder_selection::CanRenameTogether(paths)) {
        MessageBoxW(owner, L"所选项目包含重复路径，或同时选择了文件夹和其中的项目。请分开重命名。", L"批量重命名", MB_ICONWARNING);
        return {};
    }
    std::vector<Rename> rows;
    for (const auto& path : paths) rows.push_back({path, {}, selected.TargetOf(path)});
    DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(201), owner, Dialog,
                    reinterpret_cast<LPARAM>(&rows));
    std::vector<finder_trash::RenamedItem> changed;
    for (size_t i = 0; i < rows.size(); ++i)
        if (rows[i].completed) changed.push_back({rows[i].source.wstring(), paths[i], rows[i].target});
    return changed;
}
