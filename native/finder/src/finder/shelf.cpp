#include "shelf.h"
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <algorithm>

namespace shelf {
namespace {
using Microsoft::WRL::ComPtr;
std::vector<std::wstring> paths;
size_t revision;
std::vector<std::vector<std::wstring>> batches;
size_t current;
void Reconcile() {
    for (auto& batch : batches)
        std::erase_if(batch, [](const auto& p) { return std::find(paths.begin(), paths.end(), p) == paths.end(); });
    std::erase_if(batches, [](const auto& b) { return b.empty(); });
    if (current >= batches.size()) current = 0;
}

ctxmenu::Item Action(std::wstring label, int id, bool disabled = false) {
    ctxmenu::Item item;
    item.label = std::move(label);
    item.id = id;
    item.disabled = disabled;
    return item;
}

HRESULT Transfer(HWND owner, const std::wstring& destination, bool move) {
    ComPtr<IShellItem> directory;
    HRESULT hr = SHCreateItemFromParsingName(destination.c_str(), nullptr, IID_PPV_ARGS(&directory));
    if (FAILED(hr)) return hr;
    ComPtr<IFileOperation> operation;
    hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&operation));
    if (FAILED(hr)) return hr;
    hr = operation->SetOwnerWindow(owner);
    if (FAILED(hr)) return hr;
    hr = operation->SetOperationFlags(FOFX_ADDUNDORECORD | FOF_ALLOWUNDO);
    if (FAILED(hr)) return hr;
    for (const auto& path : paths) {
        ComPtr<IShellItem> source;
        hr = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&source));
        if (FAILED(hr)) return hr;
        hr = move ? operation->MoveItem(source.Get(), directory.Get(), nullptr, nullptr)
                  : operation->CopyItem(source.Get(), directory.Get(), nullptr, nullptr);
        if (FAILED(hr)) return hr;
    }
    hr = operation->PerformOperations();
    if (FAILED(hr)) return hr;
    BOOL cancelled = FALSE;
    hr = operation->GetAnyOperationsAborted(&cancelled);
    if (FAILED(hr)) return hr;
    return cancelled ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : S_OK;
}
}

const std::vector<std::wstring>& Paths() { return paths; }
size_t Revision() { return revision; }
const std::vector<std::wstring>& Batch() { return batches.empty() ? paths : batches[current]; }
void Cycle() { if (!batches.empty()) current = (current+1) % batches.size(); }
void RemoveBatch() {
    auto removed = Batch();
    for (auto& p : removed) std::erase(paths,p);
    Reconcile(); ++revision;
}
void Drag(HWND owner, bool all, bool keepCopies) {
    const auto files = all ? paths : Batch();
    if (files.empty()) return;
    std::vector<PIDLIST_ABSOLUTE> ids;
    HRESULT hr = S_OK;
    for (const auto& file : files) {
        PIDLIST_ABSOLUTE id = nullptr;
        hr = SHParseDisplayName(file.c_str(),nullptr,&id,0,nullptr);
        if (FAILED(hr)) break;
        ids.push_back(id);
    }
    ComPtr<IShellItemArray> items;
    std::vector<PCIDLIST_ABSOLUTE> entries(ids.begin(),ids.end());
    if (SUCCEEDED(hr)) hr = SHCreateShellItemArrayFromIDLists(static_cast<UINT>(entries.size()), entries.data(), &items);
    for (auto id : ids) CoTaskMemFree(id);
    ComPtr<IDataObject> data;
    if (SUCCEEDED(hr)) hr = items->BindToHandler(nullptr,BHID_DataObject,IID_PPV_ARGS(&data));
    DWORD effect = DROPEFFECT_NONE;
    if (SUCCEEDED(hr)) hr = SHDoDragDrop(owner,data.Get(),nullptr,DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK,&effect);
    if (hr == DRAGDROP_S_DROP && (effect == DROPEFFECT_MOVE || (effect == DROPEFFECT_COPY && !keepCopies))) {
        for (const auto& file : files) std::erase(paths,file);
        Reconcile(); ++revision;
    }
    if (FAILED(hr)) MessageBoxW(owner,L"无法拖出所选文件。",L"文件暂存区",MB_ICONERROR);
}

ctxmenu::Item Menu(const std::vector<std::wstring>& selection, const std::wstring& destination) {
    auto menu = Action(L"文件暂存区（" + std::to_wstring(paths.size()) + L"）", 0);
    menu.sub.push_back(Action(L"加入选中项目", Add, selection.empty()));
    menu.sub.push_back(Action(L"复制到当前文件夹", Copy, paths.empty() || destination.empty()));
    menu.sub.push_back(Action(L"移动到当前文件夹", Move, paths.empty() || destination.empty()));
    for (size_t i = 0; i < paths.size(); ++i)
        menu.sub.push_back(Action(L"移出：" + paths[i], RemoveFirst + static_cast<int>(i)));
    menu.sub.push_back(Action(L"清空暂存区", Clear, paths.empty()));
    return menu;
}

bool Handle(HWND owner, int command, const std::vector<std::wstring>& selection, const std::wstring& destination) {
    if (command < Add) return false;
    ++revision;
    if (command == Add) {
        std::vector<std::wstring> added;
        for (const auto& path : selection)
            if (std::find(paths.begin(), paths.end(), path) == paths.end()) { paths.push_back(path); added.push_back(path); }
        if (!added.empty()) { batches.insert(batches.begin(),std::move(added)); current = 0; }
    } else if (command == Clear) {
        paths.clear();
    } else if (command == Copy || command == Move) {
        const HRESULT result = Transfer(owner, destination, command == Move);
        if (result == S_OK) paths.clear();
        else if (result != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
            wchar_t* message = nullptr;
            FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_IGNORE_INSERTS,
                nullptr, result, 0, reinterpret_cast<wchar_t*>(&message), 0, nullptr);
            MessageBoxW(owner, message ? message : L"文件操作失败。", L"文件暂存区", MB_ICONERROR);
            LocalFree(message);
        }
        if (command == Move && result != S_OK) {
            std::erase_if(paths, [](const std::wstring& path) {
                if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
                const DWORD error = GetLastError();
                return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
            });
        }
    } else if (static_cast<size_t>(command - RemoveFirst) < paths.size()) {
        paths.erase(paths.begin() + (command - RemoveFirst));
    }
    Reconcile();
    return true;
}
}
