// Start menu's popup menus, keyboard navigation, Windows Start sync and layout refresh.
#include "ui/start_menu.h"

#include "localization.h"
#include "log.h"

#include <shlobj.h>

#include <algorithm>

namespace atrium {

namespace {

D2D1_COLOR_F Alpha(D2D1_COLOR_F c, float a) { return D2D1::ColorF(c.r, c.g, c.b, c.a * a); }

constexpr int kOpen = 1, kPinBar = 2, kPinStart = 3, kRemove = 4, kOutOfFolder = 5, kRename = 6, kUngroup = 7, kRemoveFolder = 8, kReset = 9, kHide = 10,
              kUnhide = 11, kShowHidden = 12, kAdmin = 13, kLocation = 14, kSyncPins = 15, kSyncFolders = 16, kSyncBoth = 17, kSize = 18,
              kIcon = kSize + StartLayout::kSizes;

template<class CloseFn> void FinishMenuClose(Surface& surface, GlassMenu* menu, bool& menuOpen, CloseFn&& close)
{
    menuOpen = false;
    if (!surface.Visible())
        return;
    // Back to the start menu, unless the click that closed the menu went to another window.
    HWND fg = GetForegroundWindow();
    if (!fg || fg == surface.Hwnd() || (menu && fg == menu->Hwnd()))
        SetForegroundWindow(surface.Hwnd());
    else
        close();
}

bool TileHasApp(const std::vector<StartTile>& tiles, const std::wstring& id)
{
    for (const StartTile& t : tiles)
        if (t.id == id || std::ranges::any_of(t.apps, [&](const StartTile& a) { return a.id == id; }))
            return true;
    return false;
}

void MergeWindowsFolder(std::vector<StartTile>& tiles, const CatalogFolder& f, bool win10Both, const std::vector<std::wstring>& hidden, size_t& apps,
                        size_t& newFolders)
{
    std::vector<StartTile> missing;
    for (const CatalogApp& a : f.apps) {
        const bool isHidden = std::ranges::find(hidden, a.id) != hidden.end();
        if (!TileHasApp(tiles, a.id) && !isHidden && std::ranges::none_of(missing, [&](const StartTile& m) { return m.id == a.id; }))
            missing.push_back({a.id, a.name, {}});
    }
    if (!f.folder || (win10Both && missing.size() == 1)) {
        apps += missing.size();
        tiles.insert(tiles.end(), std::make_move_iterator(missing.begin()), std::make_move_iterator(missing.end()));
        return;
    }
    const std::wstring fname = f.name.empty() ? Tr(L"New folder") : f.name;
    auto same = std::ranges::find_if(tiles, [&](const StartTile& t) { return t.Folder() && t.name == fname; });
    if (same != tiles.end()) {
        apps += missing.size();
        same->apps.insert(same->apps.end(), missing.begin(), missing.end());
    } else if (missing.size() >= 2) {
        apps += missing.size();
        ++newFolders;
        StartLayout ids;
        ids.tiles = tiles;
        tiles.push_back({ids.NewFolderId(), fname, std::move(missing)});
    }
}

} // namespace

void StartMenu::Rebuild()
{
    ClearItemHits();
    std::vector<Tile> oldTiles;
    oldTiles.swap(tiles_);
    std::vector<Row> oldRows;
    if (Listing())
        oldRows.swap(query_.empty() ? list_ : results_);
    std::map<std::wstring, const CatalogApp*> known;
    for (const CatalogApp& a : view_->apps)
        known.emplace(a.id, &a);
    for (const CatalogApp& a : view_->pins)
        known.emplace(a.id, &a);
    SyncWindowsPins();
    if (!layout_.custom)
        BuildDefaultTiles();
    else
        BuildCustomTiles(known);
    std::vector<std::wstring> ids;
    for (const Tile& t : tiles_) {
        // A folder's apps are read ahead with the tiles': opening it must find them there.
        if (!t.folder) {
            ids.push_back(t.key);
            continue;
        }
        for (const CatalogApp& a : t.apps)
            ids.push_back(a.id);
    }
    catalog_.SetStartIds(std::move(ids));
    if (allApps_)
        list_ = AllApps();
    if (!query_.empty())
        results_ = Results();

    const StartMenuRefresh refresh{oldTiles, tiles_, layout_.custom};
    contextFolder_ = refresh.TileIndex(contextFolder_);
    const int oldFolder = folder_;
    folder_ = refresh.TileIndex(oldFolder);
    page_ = std::clamp(page_, 0, Pages() - 1);
    if (oldFolder >= 0 && !folderClosing_) {
        sel_ = refresh.FolderItem(oldFolder, folder_, sel_);
        folderPage_ = sel_ >= 0 ? sel_ / (FolderCols() * FolderRows()) : std::clamp(folderPage_, 0, FolderPages() - 1);
    } else if (Listing()) {
        sel_ = refresh.RowIndex(oldRows, RowsShown(), sel_, !query_.empty());
        EnsureVisible();
    } else {
        sel_ = refresh.TileIndex(sel_);
        if (sel_ >= 0)
            page_ = sel_ / PerPage();
    }
    if (folder_ < 0)
        folderClosing_ = false;
    if (naming_)
        RefreshNaming();
}

void StartMenu::OpenSyncMenu()
{
    if (!menu)
        return;
    const float s = surface_.Scale();
    const D2D1_RECT_F b = SyncButton();
    const POINT at = surface_.ContentToScreen(POINT{LONG(b.left * s) + OffsetXPx(), LONG((b.bottom + 6) * s) + OffsetPx()});
    std::vector<MenuEntry> entries = {{Tr(L"Sync with the Windows start menu"), 0, false, true, true},
                                      {Tr(L"Pinned apps and folders"), kSyncBoth},
                                      {Tr(L"Pinned apps only"), kSyncPins},
                                      {Tr(L"Folders and their apps only"), kSyncFolders}};
    if (!view_->loaded || pendingSync_.on)
        for (MenuEntry& e : entries)
            e.disabled = true;
    menuOpen_ = true;
    menu->Open(
        std::move(entries), at, MenuPlace::Below,
        [this](int cmd) {
            if (cmd == kSyncPins || cmd == kSyncFolders || cmd == kSyncBoth)
                SyncFromWindows(cmd != kSyncFolders, cmd != kSyncPins);
        },
        [this] { FinishMenuClose(surface_, menu, menuOpen_, [this] { Close(false); }); });
}

// An arrangement of the user's own still takes what is pinned to the Windows start menu later: it
// joins at the end (#63). A pin the user removed here stays out; one unpinned in Windows and pinned
// again is new again.
void StartMenu::SyncWindowsPins()
{
    if ((pendingSync_.on && pendingSync_.pins) || !layout_.custom || !view_->loaded || view_->pins.empty())
        return; // no complete list of the Windows pins (the export can fail): nothing to compare
    std::vector<std::wstring> now;
    now.reserve(view_->pins.size());
    for (const CatalogApp& p : view_->pins)
        now.push_back(p.id);
    if (!layout_.windowsPinsKnown) { // an arrangement from before: today's pins are its starting point
        layout_.windowsPins = now;
        layout_.windowsPinsKnown = true;
        SaveStartLayout(layout_);
        return;
    }
    auto has = [](const std::vector<std::wstring>& list, const std::wstring& id) { return std::ranges::find(list, id) != list.end(); };
    size_t added = 0;
    for (const CatalogApp& p : view_->pins)
        if (!has(layout_.windowsPins, p.id) && !TileHasApp(layout_.tiles, p.id) && !Hidden(p.id)) {
            layout_.tiles.push_back({p.id, p.name, {}});
            ++added;
        }
    if (added || now != layout_.windowsPins) {
        layout_.windowsPins = std::move(now);
        layout_.Clamp();
        SaveStartLayout(layout_);
        if (added)
            Log(L"start: %zu new Windows start pin(s) added at the end", added);
    }
}

// Pins in the Windows order, at the end; a folder of All apps as a folder of its own (one of the
// same name already here takes the apps it lacks). An app already somewhere in the menu stays where
// it is; hidden apps stay hidden.
void StartMenu::SyncFromWindows(bool pins, bool folders, bool refresh)
{
    if (refresh) {
        pendingSync_ = {true, pins, folders};
        catalog_.Refresh(true);
        return;
    }
    const bool win10Both = pins && folders && catalog_.StartMenuUsesXml();
    const auto& windowsFolders = win10Both ? view_->pinGroups : view_->folders;
    size_t apps = 0, newFolders = 0;
    Arrange([&](std::vector<StartTile>& tiles) {
        if (pins && !win10Both)
            for (const CatalogApp& p : view_->pins)
                if (!TileHasApp(tiles, p.id) && !Hidden(p.id)) {
                    tiles.push_back({p.id, p.name, {}});
                    ++apps;
                }
        if (folders)
            for (const CatalogFolder& f : windowsFolders)
                MergeWindowsFolder(tiles, f, win10Both, layout_.hidden, apps, newFolders);
        if (pins) {
            layout_.windowsPins.clear();
            for (const CatalogApp& p : view_->pins)
                layout_.windowsPins.push_back(p.id);
            layout_.windowsPinsKnown = true;
        }
    });
    Log(L"start: synced with the Windows start menu: %zu app(s), %zu new folder(s) (%zu pins, %zu folders there)", apps, newFolders, view_->pins.size(),
        folders ? windowsFolders.size() : size_t(0));
}

std::vector<MenuEntry> StartMenu::BuildContextEntries(const std::wstring& id, CatalogApp& app, int& folder) const
{
    std::vector<MenuEntry> entries;
    bool isApp = false, inFolder = false;
    if (id.starts_with(L"tile:")) {
        const int i = ParseIndex(id, 5);
        if (i < 0 || i >= int(tiles_.size()))
            return entries;
        if (tiles_[size_t(i)].folder)
            folder = i;
        else
            app = tiles_[size_t(i)].app, isApp = true;
    } else if (id.starts_with(L"fapp:")) {
        const int i = ParseIndex(id, 5);
        if (folder_ < 0 || i < 0 || i >= int(tiles_[size_t(folder_)].apps.size()))
            return entries;
        app = tiles_[size_t(folder_)].apps[size_t(i)];
        isApp = inFolder = true;
    } else if (id.starts_with(L"row:")) {
        const auto& rows = RowsShown();
        const size_t i = size_t(ParseIndex(id, 4));
        if (i >= rows.size() || rows[i].letter)
            return entries;
        if (rows[i].folder >= 0)
            folder = rows[i].folder;
        else
            app = rows[i].app, isApp = true;
    }
    if (isApp) {
        entries.push_back({Tr(L"Open"), kOpen});
        if (!AppCatalog::FileLocation(app).empty()) {
            entries.push_back({Tr(L"Run as administrator"), kAdmin});
            entries.push_back({Tr(L"Open File Location"), kLocation});
        }
        entries.push_back({});
        entries.push_back({Tr(L"Pin to taskbar"), kPinBar});
        if (!OnStart(app.id)) {
            entries.push_back({Tr(L"Pin to Start"), kPinStart});
        } else {
            entries.push_back({Tr(L"Rename"), kRename});
            if (inFolder)
                entries.push_back({Tr(L"Remove from folder"), kOutOfFolder});
            entries.push_back({Tr(L"Remove from Start"), kRemove});
        }
        entries.push_back(Hidden(app.id) ? MenuEntry{Tr(L"Unhide"), kUnhide} : MenuEntry{Tr(L"Hide"), kHide});
    } else if (folder >= 0) {
        entries = {{Tr(L"Open"), kOpen}, {Tr(L"Rename"), kRename}, {}, {Tr(L"Ungroup folder"), kUngroup}, {Tr(L"Remove from Start"), kRemoveFolder}};
    } else if (id.empty() && !Listing() && folder_ < 0) {
        const wchar_t* const kNames[] = {Tr(L"Small"), Tr(L"Medium"), Tr(L"Large"), Tr(L"Huge")};
        entries.push_back({Tr(L"Menu size"), 0, false, true, true});
        for (int grid = 0; grid <= room_; ++grid)
            entries.push_back({kNames[grid], kSize + grid, grid == grid_});
        entries.push_back({});
        entries.push_back({Tr(L"Icon size"), 0, false, true, true});
        for (int icon = 0; icon < StartLayout::kSizes; ++icon)
            entries.push_back({kNames[icon], kIcon + icon, icon == layout_.icon});
        if (!layout_.hidden.empty()) {
            entries.push_back({});
            entries.push_back({Tr(L"Show hidden apps"), kShowHidden});
        }
        if (layout_.custom) {
            entries.push_back({});
            entries.push_back({Tr(L"Restore Windows Start pins"), kReset});
        }
    }
    return entries;
}

void StartMenu::RunContextCommand(int cmd, const CatalogApp& app, int folder)
{
    if (cmd >= kSize && cmd < kSize + 4) {
        SetSize(cmd - kSize, layout_.icon);
        SaveStartLayout(layout_);
        Log(L"start: sized to %d x %d tiles", cols_, rows_);
        if (onSize)
            onSize(SizeName());
        return;
    }
    if (cmd >= kIcon && cmd < kIcon + 4) {
        SetSize(layout_.size, cmd - kIcon);
        SaveStartLayout(layout_);
        Log(L"start: icons %.0f DIP (%d px), %d x %d tiles", IconSize(), IconPx(), cols_, rows_);
        if (onIcon)
            onIcon(IconSizeName());
        return;
    }
    switch (cmd) {
    case kOpen:
        if (folder >= 0)
            OpenFolder(folder);
        else
            Launch(app);
        break;
    case kAdmin:
        Close(true);
        AppCatalog::LaunchAsAdmin(app);
        break;
    case kLocation:
        Close(true);
        if (PIDLIST_ABSOLUTE item = ILCreateFromPathW(AppCatalog::FileLocation(app).c_str())) {
            SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
            ILFree(item);
        }
        break;
    case kPinBar:
        if (onPin)
            onPin(AppCatalog::PinFor(app));
        break;
    case kPinStart: PinToStart(app); break;
    case kRemove:
        Arrange([&](std::vector<StartTile>& tiles) { TakeTile(tiles, app.id); });
        Log(L"start: %s removed from the start menu", app.name.c_str());
        break;
    case kShowHidden: ShowHidden(); break;
    case kHide: SetHidden(app, true); break;
    case kUnhide: SetHidden(app, false); break;
    case kOutOfFolder: {
        if (folder < 0 || !tiles_[size_t(folder)].Contains(app.id))
            return;
        const auto openKey = tiles_[size_t(folder)].key;
        Arrange([&](std::vector<StartTile>& tiles) { // next to its folder on the grid
            std::optional<StartTile> moved = TakeTile(tiles, app.id);
            if (!moved)
                return;
            auto at = std::ranges::find_if(tiles, [&](const StartTile& t) { return t.id == openKey; });
            tiles.insert(at == tiles.end() ? at : at + 1, std::move(*moved));
        });
        break;
    }
    case kRename:
        if (folder >= 0)
            OpenFolder(folder);
        StartNaming(folder >= 0 ? L"" : app.id);
        break;
    case kUngroup:
    case kRemoveFolder: {
        const auto folderKey = tiles_[size_t(folder)].key;
        if (folder_ == folder) {
            folder_ = -1;
            folderClosing_ = naming_ = false;
            sel_ = kStartSelectionLost;
        }
        Arrange([&](std::vector<StartTile>& tiles) {
            if (cmd == kRemoveFolder)
                RemoveStartFolder(tiles, folderKey);
            else
                UngroupStartFolder(tiles, folderKey);
        });
        Log(cmd == kRemoveFolder ? L"start: folder %s removed from the start menu" : L"start: folder %s ungrouped", folderKey.c_str());
        break;
    }
    case kReset:
        layout_.custom = false;
        layout_.tiles.clear();
        SaveStartLayout(layout_);
        Rebuild();
        surface_.Invalidate();
        Log(L"start: back to the Windows start menu's pins");
        break;
    default: break;
    }
}

void StartMenu::ContextMenu(const std::wstring& id, POINT screen)
{
    if (!menu)
        return;
    FinishNaming(true);
    CatalogApp app;
    int folder = -1;
    std::vector<MenuEntry> entries = BuildContextEntries(id, app, folder);
    if (entries.empty())
        return;
    contextFolder_ = folder >= 0 ? folder : folder_;
    menuOpen_ = true;
    menu->Open(
        std::move(entries), screen, MenuPlace::Below,
        [this, app, folderMenu = folder >= 0](int cmd) {
            if (folderMenu && contextFolder_ < 0)
                return;
            RunContextCommand(cmd, app, folderMenu || cmd == kOutOfFolder ? contextFolder_ : -1);
        },
        [this] {
            contextFolder_ = -1;
            FinishMenuClose(surface_, menu, menuOpen_, [this] { Close(false); });
        });
    surface_.Invalidate();
}

void StartMenu::StartNaming(const std::wstring& key)
{
    auto begin = [&](const std::wstring& k, const std::wstring& hit, const std::wstring& draft) {
        naming_ = true, namingKey_ = k, namingHit_ = hit, nameDraft_ = draft;
        surface_.Invalidate();
    };
    if (key.empty() || key.starts_with(L"folder:")) {
        if (folder_ >= 0 && !folderClosing_)
            begin(tiles_[size_t(folder_)].key, L"ftitle", tiles_[size_t(folder_)].name);
        return;
    }
    if (Listing()) {
        ClearItemHits();
        sel_ = -1;
        query_.clear(), composition_.clear(), results_.clear(), allApps_ = searchFocused_ = false;
    }
    for (size_t i = 0; i < tiles_.size(); ++i) {
        if (!tiles_[i].folder && tiles_[i].key == key) {
            if (folder_ >= 0)
                CloseFolder();
            SetPage(int(i) / std::max(1, PerPage()));
            begin(key, L"tile:" + std::to_wstring(i), tiles_[i].name);
            return;
        }
        if (tiles_[i].folder)
            for (size_t k = 0; k < tiles_[i].apps.size(); ++k)
                if (tiles_[i].apps[k].id == key) {
                    if (folder_ != int(i) || folderClosing_)
                        OpenFolder(int(i));
                    begin(key, L"fapp:" + std::to_wstring(k), tiles_[i].apps[k].name);
                    return;
                }
    }
}

void StartMenu::RefreshNaming()
{
    if (namingHit_ == L"ftitle") {
        if (folder_ >= 0) {
            namingKey_ = tiles_[size_t(folder_)].key;
            return;
        }
    } else if (namingHit_.starts_with(L"tile:")) {
        const auto tile = std::ranges::find(tiles_, namingKey_, &Tile::key);
        if (tile != tiles_.end()) {
            const int index = int(tile - tiles_.begin());
            namingHit_ = L"tile:" + std::to_wstring(index);
            page_ = index / PerPage();
            return;
        }
    } else if (folder_ >= 0) {
        const auto& apps = tiles_[size_t(folder_)].apps;
        const auto app = std::ranges::find(apps, namingKey_, &CatalogApp::id);
        if (app != apps.end()) {
            const int index = int(app - apps.begin());
            namingHit_ = L"fapp:" + std::to_wstring(index);
            folderPage_ = index / (FolderCols() * FolderRows());
            return;
        }
    }
    FinishNaming(false);
}

void StartMenu::FinishNaming(bool keep)
{
    if (!naming_)
        return;
    naming_ = false;
    std::wstring name = nameDraft_;
    while (!name.empty() && iswspace(name.back()))
        name.pop_back();
    while (!name.empty() && iswspace(name.front()))
        name.erase(name.begin());
    const std::wstring key = std::move(namingKey_);
    namingKey_.clear();
    namingHit_.clear();
    if (keep) {
        if (key.starts_with(L"folder:")) {
            if (folder_ >= 0 && !name.empty() && name != tiles_[size_t(folder_)].name) {
                Arrange([&](std::vector<StartTile>& tiles) {
                    if (auto it = std::ranges::find_if(tiles, [&](const StartTile& t) { return t.id == key; }); it != tiles.end())
                        it->name = name;
                });
                Log(L"start: folder renamed to '%s'", name.c_str());
            }
        } else {
            std::wstring orig;
            for (const Tile& t : tiles_)
                if (!t.folder && t.key == key)
                    orig = t.app.name;
            const std::wstring alias = (!name.empty() && name == orig) ? L"" : name;
            Arrange([&](std::vector<StartTile>& tiles) { ApplyTileAlias(tiles, key, alias); });
        }
    }
    surface_.Invalidate();
}

void StartMenu::PaintHoverTip(Canvas& c, const Theme& t, std::vector<ShapeDip>& shapes)
{
    if (nameTips_.empty())
        return;
    const D2D1_RECT_F b = MainRect();
    const float sz = std::max(11.5f, LabelSize());
    const float capH = (c.Caret(L"A", b, sz, DWRITE_FONT_WEIGHT_NORMAL, 0).bottom - b.top) + 8.f;
    for (const auto& tip : nameTips_) {
        const float capW = std::min(b.right - b.left - 16.f, c.TextWidth(tip.text, sz) + 20.f);
        const float left = std::clamp((tip.rect.left + tip.rect.right - capW) / 2.f, b.left + 8.f, b.right - 8.f - capW);
        const float top = std::clamp(tip.rect.top - 2.f, b.top + 8.f, b.bottom - 8.f - capH);
        const D2D1_RECT_F cap = D2D1::RectF(left, top, left + capW, top + capH);
        ShapeDip shape{cap, capH / 2.f};
        shape.fade = 1 - tip.opacity;
        shapes.push_back(shape);
        c.MaskRounded(cap, capH / 2.f, D2D1_COMPOSITE_MODE_DESTINATION_OUT, tip.opacity);
        c.Fill(cap, capH / 2.f, Alpha(c.panel ? t.panel : t.card, tip.opacity));
        c.Stroke(cap, capH / 2.f, Alpha(t.border, tip.opacity), 1.f);
        c.Text(tip.text, D2D1::RectF(cap.left + 10.f, cap.top, cap.right - 10.f, cap.bottom), sz, Alpha(t.text, tip.opacity), DWRITE_FONT_WEIGHT_NORMAL, 1);
    }
}

bool StartMenu::KeyDown(WPARAM key)
{
    if (naming_)
        return key == VK_LEFT || key == VK_RIGHT || key == VK_UP || key == VK_DOWN; // the name is typed, not navigated
    if (powerOpen_ && (key == VK_UP || key == VK_DOWN)) {
        powerSel_ = std::clamp(powerSel_ < 0 ? 0 : powerSel_ + (key == VK_DOWN ? 1 : -1), 0, int(power_.size()) - 1);
        surface_.Invalidate();
        return true;
    }
    switch (key) {
    case VK_UP: MoveSelection(0, -1); return true;
    case VK_DOWN: MoveSelection(0, 1); return true;
    case VK_LEFT: MoveSelection(-1, 0); return true;
    case VK_RIGHT: MoveSelection(1, 0); return true;
    case VK_F2:
        StartNaming(); // the open folder's name
        return true;
    case VK_PRIOR:
    case VK_NEXT:
        if (!Listing() && folder_ < 0) {
            SetPage(page_ + (key == VK_NEXT ? 1 : -1));
            return true;
        }
        return false;
    default: return false;
    }
}

bool StartMenu::NamingChar(wchar_t ch)
{
    if (ch == 27)
        FinishNaming(false);
    else if (ch == 13)
        FinishNaming(true);
    else if (ch == 8 && !nameDraft_.empty())
        nameDraft_.pop_back();
    else if (ch >= 32 && nameDraft_.size() < (namingKey_.starts_with(L"folder:") ? 24u : 64u))
        nameDraft_ += ch;
    surface_.Invalidate();
    return true;
}

bool StartMenu::Character(wchar_t ch)
{
    if (naming_)
        return NamingChar(ch);
    if (ch == 27) { // Esc: one step back at a time, then close
        if (powerOpen_) {
            powerOpen_ = false;
            surface_.Invalidate();
        } else if (folder_ >= 0 && !folderClosing_) {
            CloseFolder();
        } else if (!query_.empty()) {
            Activate(L"clear");
        } else if (allApps_) {
            Activate(L"allapps");
        } else {
            Close(false);
        }
    } else if (ch == 13) {
        if (powerOpen_) {
            RunPower(powerSel_);
        } else if (folder_ >= 0 && !folderClosing_) {
            if (sel_ >= 0)
                Activate(L"fapp:" + std::to_wstring(sel_));
        } else if (Listing()) {
            const int i = SelectedRow();
            if (i >= 0)
                Activate(L"row:" + std::to_wstring(i));
        } else if (sel_ >= 0) {
            Activate(L"tile:" + std::to_wstring(sel_));
        }
    } else if (ch == 8) {
        if (!query_.empty()) {
            query_.pop_back();
            if (query_.empty())
                Restage();
        }
        RefreshSearch();
    } else if (ch >= 32 && query_.size() < 64) {
        searchFocused_ = true;
        CloseFolder(); // typing searches, wherever the menu was
        if (query_.empty())
            Restage(); // the results slide in
        query_ += ch;
        powerOpen_ = false;
        RefreshSearch();
        PlaceIme();
    }
    return true;
}

bool StartMenu::DismissPowerCard()
{
    powerOpen_ = false;
    powerSel_ = -1;
    pressed_.clear();
    surface_.Invalidate();
    return true;
}

void StartMenu::StepPowerCard(Canvas& c, float dt, bool& animating)
{
    if (!powerOpen_ && powerGrow_ <= 0)
        return;
    // The power card springs out of its corner as popups open (kPop) and folds back as the folder does.
    const float goal = powerOpen_ ? 1.f : 0.f;
    (powerOpen_ ? motion::kPop : kFolderClose).Step(powerGrow_, powerV_, goal, dt / 1000);
    if (motion::Spring::AtRest(powerGrow_, powerV_, goal) || (!powerOpen_ && powerGrow_ < 0.01f)) {
        powerGrow_ = goal;
        powerV_ = 0;
    } else {
        c.Continue();
        animating = true;
    }
}

void StartMenu::PaintPowerCard(Canvas& c, const Theme& t, std::vector<ShapeDip>& shapes)
{
    if (powerGrow_ <= 0)
        return;
    const D2D1_RECT_F full = PowerRect();
    const float k = 0.5f + 0.5f * powerGrow_;
    const float u = std::clamp(powerGrow_, 0.f, 1.f);
    const float glassAlpha = u * u * (3.f - 2.f * u);
    const D2D1_RECT_F pc = D2D1::RectF(full.right - (full.right - full.left) * k, full.bottom - (full.bottom - full.top) * k, full.right, full.bottom);
    const float r = PowerRadius() * std::min(k, 1.f);
    ShapeDip shape{pc, r};
    shape.fade = 1.f - glassAlpha;
    shapes.push_back(shape);
    if (c.panel)
        c.Fill(pc, r, Alpha(t.panel, glassAlpha));
    PaintPower(c, t);
}

// Power choices, in their own piece of glass above the power button.
void StartMenu::PaintPower(Canvas& c, const Theme& t)
{
    D2D1_RECT_F card = PowerRect();
    // The rows grow with the card from its corner; they fade in a little behind it.
    c.BeginGroup(std::clamp((powerGrow_ - 0.15f) / 0.6f, 0.f, 1.f), 0.5f + 0.5f * powerGrow_, card.right, card.bottom);
    constexpr float kRowInset = 8;
    const float rowR = std::max(4.f, PowerRadius() - kRowInset); // nested in the card's corners
    for (int i = 0; i < int(power_.size()); ++i) {
        D2D1_RECT_F row = D2D1::RectF(card.left + kRowInset, card.top + kPowerPad + kPowerRowH * float(i), card.right - kRowInset,
                                      card.top + kPowerPad + kPowerRowH * float(i + 1));
        std::wstring id = L"pw:" + std::to_wstring(i);
        float hv = Hover(c, id, hover_ == id || powerSel_ == i);
        if (hv > 0)
            c.Fill(row, rowR, powerSel_ == i && hover_ != id ? Alpha(t.accent, 0.24f * hv) : Alpha(t.hover, hv));
        c.Glyph(power_[size_t(i)].glyph, D2D1::RectF(row.left + 6, row.top, row.left + 38, row.bottom), 15, t.text);
        c.Text(power_[size_t(i)].name, D2D1::RectF(row.left + 44, row.top, row.right - 8, row.bottom), 14, t.text);
        if (powerOpen_)
            hits_.push_back({row, id});
    }
    c.EndGroup();
}

} // namespace atrium
