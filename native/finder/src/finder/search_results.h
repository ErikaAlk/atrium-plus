#pragma once
#include "selection_paths.h"
#include "recycle_identity.h"
#include <functional>
#include <map>
#include <utility>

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

// 右键菜单会分发目录更新消息。保留打开菜单时的路径顺序和身份，后续命令共用同一份选择。
class Selection {
    std::map<std::wstring, finder_trash::Target> original;
public:
    const std::vector<std::wstring> paths;
    explicit Selection(std::vector<std::wstring> selected, bool capture = true) : paths(std::move(selected)) {
        if (capture)
            for (const auto& path : paths) original.emplace(path, finder_trash::Target::Capture(path));
    }
    const finder_trash::Target& TargetOf(const std::wstring& path) const { return original.at(path); }
    bool Unchanged(const std::wstring& path) const {
        auto it = original.find(path);
        return it != original.end() && it->second.Matches(path);
    }
    bool Current() const {
        return std::ranges::all_of(original, [](const auto& item) { return item.second.Matches(item.first); });
    }
    Changes AfterDelete(const std::vector<std::wstring>& selected) const {
        Changes changes;
        for (const auto& path : selected) {
            const auto& target = TargetOf(path);
            if (!target.identity && !target.attributes) continue;
            if (Missing(path)) changes.removed.push_back(path);
            else if (target.Matches(path)) changes.retained.insert(path);
        }
        return changes;
    }
    std::vector<finder_trash::DeletedItem> Restorable(const Paths& retained) const {
        std::vector<finder_trash::DeletedItem> items;
        items.reserve(paths.size());
        for (const auto& path : paths) {
            const auto& target = TargetOf(path);
            if (target.identity) items.push_back({path, *target.identity, retained.contains(path)});
        }
        return items;
    }
};

// 仅跟踪删除命令返回时仍存在的搜索结果。目录出现变化时，保留当前其余选择和编辑中的项目。
struct PendingDeletes {
    std::map<std::wstring, finder_trash::Target> items;

    void Track(const Selection& selection, const Paths& retained) {
        for (const auto& path : retained) items.insert_or_assign(path, selection.TargetOf(path));
    }
    bool Refresh(Paths& selected) {
        return std::erase_if(items, [&](const auto& item) {
            if (item.second.Matches(item.first)) return false;
            selected.erase(item.first);
            return true;
        }) != 0;
    }
};

}
