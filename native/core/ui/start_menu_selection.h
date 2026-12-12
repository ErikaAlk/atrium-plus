// 开始菜单重新排列时，按应用或文件夹标识恢复键盘选择。
#pragma once

#include "shell/app_catalog.h"

#include <algorithm>
#include <iterator>
#include <span>
#include <string>
#include <vector>

namespace atrium {

struct StartMenuTile {
    std::wstring key;
    std::wstring name;
    CatalogApp app;
    std::vector<CatalogApp> apps;
    bool folder = false;
};

struct StartMenuRow {
    wchar_t letter = 0; // 字母标题没有对应的应用。
    int folder = -1;    // 文件夹在网格中的位置。
    CatalogApp app;
};

// -1 表示尚未移动选择，搜索时默认选中首项。原项目消失后必须等待用户重新选择。
inline constexpr int kStartSelectionLost = -2;
inline int StartRowIndex(int selected, bool searching) { return selected == -1 && searching ? 0 : selected; }

struct StartMenuRefresh {
    std::span<const StartMenuTile> previous;
    std::span<const StartMenuTile> current;
    bool custom;

    int TileIndex(int index) const
    {
        if (index < 0 || size_t(index) >= previous.size())
            return -1;
        const auto& old = previous[size_t(index)];
        const auto matches = [&](const StartMenuTile& tile) {
            if (tile.folder != old.folder)
                return false;
            if (!tile.folder || custom)
                return tile.key == old.key;
            // Windows 文件夹的编号取决于排列次序。通过共同成员识别同名文件夹。
            if (tile.name != old.name)
                return false;
            return std::ranges::any_of(tile.apps,
                                       [&](const CatalogApp& app) { return std::ranges::find(old.apps, app.id, &CatalogApp::id) != old.apps.end(); });
        };
        const auto found = std::ranges::find_if(current, matches);
        if (found == current.end() || std::find_if(std::next(found), current.end(), matches) != current.end())
            return -1;
        return int(found - current.begin());
    }

    int FolderItem(int before, int after, int selected) const
    {
        if (after < 0)
            return kStartSelectionLost;
        const auto& old = previous[size_t(before)].apps;
        if (selected < 0 || size_t(selected) >= old.size())
            return -1;
        const auto& apps = current[size_t(after)].apps;
        auto found = std::ranges::find(apps, old[size_t(selected)].id, &CatalogApp::id);
        return found == apps.end() ? -1 : int(found - apps.begin());
    }

    int RowIndex(std::span<const StartMenuRow> oldRows, std::span<const StartMenuRow> rows, int selected, bool searching) const
    {
        int index = StartRowIndex(selected, searching);
        if (index < 0 || oldRows.empty())
            return selected;
        if (size_t(index) >= oldRows.size())
            return kStartSelectionLost;
        const auto& old = oldRows[size_t(index)];
        const int folder = TileIndex(old.folder);
        auto found = std::ranges::find_if(rows, [&](const StartMenuRow& row) {
            if (old.folder >= 0)
                return folder >= 0 && row.folder == folder;
            return !old.app.id.empty() && row.app.id == old.app.id;
        });
        return found == rows.end() ? kStartSelectionLost : int(found - rows.begin());
    }
};

} // namespace atrium
