#include "context_menu.h"
#include <shlobj.h>
#include <wrl/client.h>
#include <algorithm>

HRESULT ctxmenu::GetUIObject(HWND hwnd, const std::vector<std::wstring>& paths, REFIID riid, void** out) {
    *out = nullptr;
    if (paths.empty()) return E_INVALIDARG;
    std::vector<PIDLIST_ABSOLUTE> abs;
    HRESULT hr = S_OK;
    for (auto& p : paths) {
        PIDLIST_ABSOLUTE pidl;
        hr = SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr);
        if (FAILED(hr)) break;
        abs.push_back(pidl);
    }
    bool mixed = false;
    if (SUCCEEDED(hr) && abs.size() > 1) {
        auto folder = ILCloneFull(abs.front());
        if (!folder) hr = E_OUTOFMEMORY;
        else {
            ILRemoveLastID(folder);
            mixed = std::any_of(abs.begin() + 1, abs.end(), [folder](auto item) {
                return !ILIsParent(folder, item, TRUE);
            });
            CoTaskMemFree(folder);
        }
    }
    if (mixed && riid == IID_IContextMenu) {
        Microsoft::WRL::ComPtr<IShellFolder> desktop;
        hr = SHGetDesktopFolder(&desktop);
        if (SUCCEEDED(hr)) {
            std::vector<PCUITEMID_CHILD> ids(abs.begin(), abs.end());
            hr = desktop->GetUIObjectOf(hwnd, static_cast<UINT>(ids.size()), ids.data(), riid, nullptr, out);
        }
    } else if (mixed) {
        // 搜索和标签视图可以跨目录选择，必须保留每项的绝对路径。
        Microsoft::WRL::ComPtr<IShellItemArray> items;
        std::vector<PCIDLIST_ABSOLUTE> ids(abs.begin(), abs.end());
        hr = SHCreateShellItemArrayFromIDLists(static_cast<UINT>(ids.size()), ids.data(), &items);
        if (SUCCEEDED(hr))
            hr = items->BindToHandler(nullptr, riid == IID_IDataObject ? BHID_DataObject : BHID_SFUIObject, riid, out);
    } else if (SUCCEEDED(hr)) {
        IShellFolder* parent; PCUITEMID_CHILD child;
        hr = SHBindToParent(abs[0], IID_PPV_ARGS(&parent), &child);
        if (SUCCEEDED(hr)) {
            std::vector<PCUITEMID_CHILD> kids;
            for (auto a : abs) kids.push_back(ILFindLastID(a));
            hr = parent->GetUIObjectOf(hwnd, (UINT)kids.size(), kids.data(), riid, nullptr, out);
            parent->Release();
        }
    }
    for (auto a : abs) CoTaskMemFree(a);
    return hr;
}
