#pragma once
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <propsys.h>
#include <propkey.h>
#include <wrl/client.h>
#include <uxtheme.h>
#include <string>
#include <vector>
#pragma comment(lib, "propsys.lib")

namespace file_details {
inline HWND Create(HWND owner, bool dark) {
    HWND pane = CreateWindowExW(0, WC_LISTVIEWW, L"文件详情",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_NOSORTHEADER,
        0, 0, 0, 0, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    ListView_SetExtendedListViewStyle(pane, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    SetWindowTheme(pane, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    if (dark) {
        ListView_SetBkColor(pane, RGB(40,39,37));
        ListView_SetTextBkColor(pane, RGB(40,39,37));
        ListView_SetTextColor(pane, RGB(235,235,233));
    }
    LVCOLUMNW column{};
    column.mask = LVCF_TEXT | LVCF_WIDTH;
    column.pszText = const_cast<wchar_t*>(L"文件详情");
    ListView_InsertColumn(pane, 0, &column);
    column.pszText = const_cast<wchar_t*>(L"值");
    ListView_InsertColumn(pane, 1, &column);
    return pane;
}
inline void Resize(HWND pane, int x, int y, int width, int height) {
    MoveWindow(pane, x, y, width, height, TRUE);
    int label = MulDiv(80, GetDpiForWindow(pane), 96);
    ListView_SetColumnWidth(pane, 0, label);
    int remaining = width - label - GetSystemMetrics(SM_CXVSCROLL);
    ListView_SetColumnWidth(pane, 1, remaining > 0 ? remaining : 1);
}
using Rows = std::vector<std::pair<std::wstring, std::wstring>>;
inline Rows Read(const std::wstring& path, const std::wstring& total = {}) {
    Rows rows;
    auto row = [&](const wchar_t* name, const wchar_t* value) { rows.emplace_back(name, value); };
    Microsoft::WRL::ComPtr<IShellItem2> item;
    if (!path.empty() && SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
        auto property = [&](const wchar_t* name, REFPROPERTYKEY key) {
            PROPVARIANT value{};
            PWSTR text = nullptr;
            if (SUCCEEDED(item->GetProperty(key, &value)) && value.vt != VT_EMPTY &&
                SUCCEEDED(PSFormatForDisplayAlloc(key, value, PDFF_DEFAULT, &text)) && text && *text)
                row(name, text);
            CoTaskMemFree(text);
            PropVariantClear(&value);
        };
        property(L"名称", PKEY_ItemNameDisplay);
        property(L"类型", PKEY_ItemTypeText);
        if (total.empty()) property(L"大小", PKEY_Size);
        else row(L"大小", total.c_str());
        property(L"修改时间", PKEY_DateModified);
        property(L"创建时间", PKEY_DateCreated);
        property(L"属性", PKEY_FileAttributes);
    }
    if (!path.empty()) row(L"完整路径", path.c_str());
    return rows;
}
inline void Show(HWND pane, const std::wstring& path, const std::wstring& total = {}) {
    SendMessageW(pane, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(pane);
    for (auto& [name,value] : Read(path,total)) {
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = ListView_GetItemCount(pane);
        item.pszText = name.data();
        int index = ListView_InsertItem(pane, &item);
        ListView_SetItemText(pane, index, 1, value.data());
    }
    SendMessageW(pane, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(pane, nullptr, TRUE);
}
}
