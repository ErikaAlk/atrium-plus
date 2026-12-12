#pragma once
#include "selection_paths.h"
#include <functional>
#include <map>
#include <optional>

namespace search {

using Paths = std::set<std::wstring, finder_selection::PathLess>;

// 所有来源共用同一份限额。只有成功读到文件信息的不同路径占用名额。
class Results {
    size_t limit;
    std::function<bool(const std::wstring&)> append;
    Paths accepted;
public:
    Results(size_t max, std::function<bool(const std::wstring&)> add, Paths retained = {})
        : limit(max), append(std::move(add)), accepted(std::move(retained)) {}
    size_t Count() const { return accepted.size(); }
    bool Full() const { return Count() >= limit; }
    bool NeedWalk(const std::wstring& folder, bool refresh) const {
        return !folder.empty() && !Full() && (refresh || accepted.empty());
    }
    bool Submit(const std::wstring& path) {
        if (Full()) return false;
        if (!accepted.contains(path) && append(path)) accepted.insert(path);
        return !Full();
    }
};

inline std::wstring ExistingAncestor(std::filesystem::path folder) {
    while (!folder.empty()) {
        const auto attrs = GetFileAttributesW(folder.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) return folder.native();
        if (folder == folder.root_path()) break;
        folder = folder.parent_path();
    }
    return {};
}

inline bool Missing(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

struct Changes {
    std::vector<std::wstring> removed;
    Paths retained;
};

// 删除可能只完成了一部分。只保留同一路径、同一卷、同一文件编号的选择。
class Selection {
    struct Identity {
        DWORD volume, high, low;
        bool operator==(const Identity&) const = default;
    };
    std::map<std::wstring, Identity, finder_selection::PathLess> original;
    Paths absent;
    static std::optional<Identity> Read(const std::wstring& path) {
        HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) return {};
        BY_HANDLE_FILE_INFORMATION info{};
        const BOOL ok = GetFileInformationByHandle(file, &info);
        CloseHandle(file);
        if (!ok) return {};
        return Identity{info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
    }
public:
    Selection(const std::vector<std::wstring>& paths, bool searching) {
        if (!searching) return;
        for (const auto& path : paths) {
            if (auto id = Read(path)) original.emplace(path, *id);
            else if (Missing(path)) absent.insert(path);
        }
    }
    bool Unchanged(const std::wstring& path) const {
        auto it = original.find(path);
        return it != original.end() && Read(path) == it->second;
    }
    Changes AfterDelete(const std::vector<std::wstring>& paths) const {
        Changes changes;
        for (const auto& path : paths) {
            if (absent.contains(path)) continue;
            if (Missing(path)) changes.removed.push_back(path);
            else if (Unchanged(path)) changes.retained.insert(path);
        }
        return changes;
    }
};

}
