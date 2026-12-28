#pragma once
#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace finder_selection {

template<class Entries, class Projection = std::identity>
int IndexOf(const Entries& items, const std::wstring& path, Projection projection = {}) {
    if (path.empty()) return -1;
    const auto it = std::ranges::find(items, path, projection);
    return it == items.end() ? -1 : static_cast<int>(it - items.begin());
}

struct PathLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
};

// 保持选中顺序。目录已经包含的子项只归档一次，批量改名则须提前提示。
inline std::vector<std::wstring> TopLevel(const std::vector<std::wstring>& paths) {
    namespace fs = std::filesystem;
    std::set<fs::path> chosen;
    for (const auto& path : paths) {
        auto p = fs::path(path).lexically_normal();
        if (!p.is_absolute() || !p.has_filename()) return {};
        chosen.insert(std::move(p));
    }
    std::vector<std::wstring> result;
    std::set<fs::path> added;
    for (const auto& path : paths) {
        auto p = fs::path(path).lexically_normal();
        auto parent = p.parent_path();
        while (parent.has_filename() && !chosen.contains(parent)) parent = parent.parent_path();
        if (!chosen.contains(parent) && added.insert(p).second) result.push_back(p.native());
    }
    return result;
}

inline bool CanRenameTogether(const std::vector<std::wstring>& paths) {
    namespace fs = std::filesystem;
    std::set<std::wstring, PathLess> chosen;
    for (const auto& path : paths) {
        auto p = fs::path(path).lexically_normal();
        if (!p.is_absolute() || !p.has_filename() || !chosen.insert(p.native()).second) return false;
    }
    for (const auto& path : paths)
        for (auto parent = fs::path(path).lexically_normal().parent_path(); parent.has_filename(); parent = parent.parent_path())
            if (chosen.contains(parent.native())) return false;
    return true;
}

}
