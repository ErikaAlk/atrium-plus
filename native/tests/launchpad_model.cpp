#include "ui/launchpad_model.h"
#include "ui/start_menu_selection.h"
#include "app_menus.h"
#include "shell/shell_icon.h"

#include <shobjidl.h>
#include <winrt/base.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace atrium;

namespace {

int g_failures = 0;

void Check(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++g_failures;
    }
}

bool Near(float a, float b, float eps = 0.01f) { return std::abs(a - b) <= eps; }

void TestGridLayout()
{
    const auto large = ComputeLaunchpadGrid(1920.0f, 1080.0f);
    Check(large.cols == 7 && large.rows == 5 && large.perPage == 35, "1920x1080 uses 7x5 grid");
    Check(Near(large.iconDip, 64.0f), "large grid uses 64 DIP icons");
    Check(Near(large.gridLeft * 2.0f + large.cellW * 7.0f, 1920.0f), "large grid is horizontally centered");
    Check(Near((large.gridTop - 96.0f) * 2.0f + large.cellH * 5.0f, 1080.0f - 96.0f - 64.0f),
          "large grid is vertically centered between top and bottom reserves");

    const auto boundary = ComputeLaunchpadGrid(1200.0f, 720.0f);
    Check(boundary.cols == 7 && boundary.rows == 5 && Near(boundary.iconDip, 64.0f), "1200x720 boundary uses 7x5 grid");

    const auto medium = ComputeLaunchpadGrid(1024.0f, 600.0f);
    Check(medium.cols == 6 && medium.rows == 4 && medium.perPage == 24, "1024x600 uses 6x4 grid");
    Check(Near(medium.iconDip, 56.0f), "medium grid uses 56 DIP icons");
    Check(Near(medium.gridLeft * 2.0f + medium.cellW * 6.0f, 1024.0f), "medium grid is horizontally centered");

    const auto compact = ComputeLaunchpadGrid(800.0f, 480.0f);
    Check(compact.cols == 5 && compact.rows == 4 && compact.perPage == 20, "800x480 uses 5x4 grid");
    Check(Near(compact.iconDip, 52.0f), "compact grid uses 52 DIP icons");
    Check(compact.gridTop >= 96.0f, "compact grid respects top search bar reserve");
}

void TestPaging()
{
    Check(PageCount(0, 35) == 0, "0 items yields 0 pages");
    Check(PageCount(10, 0) == 0, "non-positive perPage yields 0 pages");
    Check(PageCount(35, 35) == 1, "exact page size yields 1 page");
    Check(PageCount(36, 35) == 2, "overflow by 1 yields 2 pages");

    const auto s0 = PageSlice(40, 0, 35);
    Check(s0.begin == 0 && s0.end == 35, "first slice covers [0, 35)");
    const auto s1 = PageSlice(40, 1, 35);
    Check(s1.begin == 35 && s1.end == 40, "second slice covers [35, 40)");
    const auto sBad = PageSlice(40, 2, 35);
    Check(sBad.begin == 0 && sBad.end == 0, "out-of-range page yields empty slice");
    const auto sNeg = PageSlice(40, -1, 35);
    Check(sNeg.begin == 0 && sNeg.end == 0, "negative page yields empty slice");
}

void TestPageIcons()
{
    std::vector<CatalogApp> apps(701), system(32);
    for (size_t i = 0; i < apps.size(); ++i)
        apps[i].id = std::to_wstring(i);
    for (size_t i = 0; i < system.size(); ++i)
        system[i].id = L"sys" + std::to_wstring(i);
    apps.back().id = L"#system";
    const auto first = LaunchpadPageIds(apps, system, L"#system", 0, 35);
    Check(first.size() == 35 && first.front() == L"0" && first.back() == L"34", "opening waits for only the first page");
    const auto next = LaunchpadPageIds(apps, system, L"#system", 1, 35);
    Check(next.size() == 35 && next.front() == L"35" && next.back() == L"69", "prefetch only the adjacent page");
    const auto last = LaunchpadPageIds(apps, system, L"#system", 20, 35);
    Check(last.size() == 9 && last.front() == L"sys0" && last.back() == L"sys8", "folder cover needs only nine icons");
    Check(LaunchpadPageIds(apps, system, L"#system", 21, 35).empty(), "no icons past the last page");
}

void TestAppSearch()
{
    const AppSearchKey wechat(CatalogApp{L"微信"});
    Check(AppQuery(L"WX").Matches(wechat) && AppQuery(L"信").Matches(wechat), "match Chinese names and pinyin initials");
    Check(AppQuery(L"od").Matches(AppSearchKey(CatalogApp{L"OneDrive"})), "match initials in mixed-case names");
    const AppSearchKey calc(CatalogApp{L"计算器", L"Microsoft.WindowsCalculator", {}, LR"(C:\Tools\CalcApp.exe)"});
    Check(AppQuery(L"calculator").Matches(calc) && AppQuery(L"app.exe").Matches(calc), "match app id or executable");
    Check(!AppQuery(L"mi").Matches(calc) && !AppQuery(L"tools").Matches(calc), "ignore short id queries and parent directories");
    Check(AppQuery(L"").Matches(calc), "empty query matches any app");
}

void TestStartSelection(const CatalogApp& a, const CatalogApp& b, const CatalogApp& c, const CatalogApp& d)
{
    const std::vector<StartMenuRow> rows{{0, -1, a}, {0, -1, b}};
    const std::vector<StartMenuRow> updated{{0, 1, {}}, {0, -1, a}, {0, -1, b}};
    const std::vector<StartMenuRow> removed{{0, -1, a}, {0, -1, c}};
    const std::vector<StartMenuTile> before{{a.id, a.name, a, {}, false}, {b.id, b.name, b, {}, false}};
    const std::vector<StartMenuTile> after{{c.id, c.name, c, {}, false}, {L"folder:1", L"记事本", {}, {a, d}, true}, before[1]};
    const StartMenuRefresh refresh{before, after, true};
    Check(refresh.TileIndex(1) == 2 && refresh.TileIndex(0) == -1, "grid follows the application, never the previous slot");
    Check(refresh.RowIndex(rows, updated, 1, true) == 2, "a folder inserted before the selected application keeps keyboard focus");
    Check(refresh.RowIndex(rows, updated, -1, true) == 1, "the implicit first search result also has an identity");
    const int lost = refresh.RowIndex(rows, removed, 1, true);
    Check(StartRowIndex(lost, true) < 0 && StartRowIndex(refresh.RowIndex(removed, updated, lost, true), true) < 0,
          "removing a result inhibits Enter across later refreshes");
    Check(StartRowIndex(-1, true) == 0 && StartRowIndex(-1, false) < 0, "typing a fresh query enables the default result");

    const std::vector<StartMenuTile> reordered{{L"folder:1", L"记事本", {}, {c, a, d}, true}, before[1]};
    const StartMenuRefresh custom{after, reordered, true};
    const std::vector<StartMenuRow> indexed{{L'J', -1, {}}, {0, 0, {}}, {0, -1, b}};
    Check(custom.RowIndex(updated, indexed, 0, false) == 1, "a moved folder keeps its identity across a letter heading");
    Check(custom.FolderItem(1, custom.TileIndex(1), 1) == 2, "a folder follows the selected shortcut after insertion");
    const StartMenuRefresh reverse{reordered, after, true};
    Check(reverse.FolderItem(0, reverse.TileIndex(0), 0) < 0, "a removed shortcut leaves its folder unselected");
    const std::vector<StartMenuTile> windows{{L"folder:1", L"其他", {}, {b, c}, true}, {L"folder:2", L"记事本", {}, {d, a}, true}};
    Check(StartMenuRefresh{reordered, windows, false}.TileIndex(0) == 1, "Windows folder numbers can change between scans");
    const std::vector<StartMenuTile> ambiguous{{L"folder:1", L"记事本", {}, {b, c}, true}, windows[1]};
    Check(StartMenuRefresh{reordered, ambiguous, false}.TileIndex(0) < 0, "two folders sharing previous members cannot inherit a rename");
    const std::vector<StartMenuTile> pair{{L"folder:1", L"记事本", {}, {a, b}, true}, {L"folder:2", L"记事本", {}, {c, d}, true}};
    const std::vector<StartMenuTile> merged{{L"folder:1", L"记事本", {}, {a, b, c}, true}, {d.id, d.name, d, {}, false}};
    const StartMenuRefresh merge{pair, merged, false};
    Check(merge.TileIndex(0) < 0 && merge.TileIndex(1) < 0, "neither folder can pass its rename or menu command to a merged folder");
    const std::vector<StartMenuRow> pairRows{{0, 0, {}}, {0, 1, {}}}, mergedRows{{0, 0, {}}};
    Check(merge.RowIndex(pairRows, mergedRows, -1, true) == kStartSelectionLost, "a merged folder cannot inherit the default search selection");
    Check(merge.RowIndex(pairRows, mergedRows, 1, true) == kStartSelectionLost, "a merged folder cannot inherit the explicit search selection");
    Check(StartMenuRefresh{pair, merged, true}.TileIndex(0) == 0, "custom folders retain their persistent key when membership changes");
    const std::vector<StartMenuTile> remaining{{L"folder:1", L"记事本", {}, {c, d}, true}};
    const StartMenuRefresh removedFolder{pair, remaining, false};
    Check(removedFolder.TileIndex(0) < 0 && removedFolder.TileIndex(1) == 0, "a reused folder number only follows its original members");
    Check(StartMenuRefresh{merged, remaining, false}.TileIndex(merge.TileIndex(1)) < 0, "another refresh cannot revive a lost folder command");
    Check(merged[0].Contains(c.id) && !merged[0].Contains(d.id), "a shortcut moved out of a folder cannot be removed from it again");
}

void TestCatalogRefresh()
{
    namespace fs = std::filesystem;
    const auto dir = fs::current_path() / (L"catalog-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(dir))
        std::terminate();
    wchar_t system[MAX_PATH]{};
    winrt::check_bool(GetSystemDirectoryW(system, ARRAYSIZE(system)));
    const auto program = fs::path(system) / L"notepad.exe";
    const auto icons = fs::path(system) / L"shell32.dll";
    auto save = [&](const fs::path& path, int icon) {
        winrt::com_ptr<IShellLinkW> link;
        winrt::check_hresult(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put())));
        winrt::check_hresult(link->SetPath(program.c_str()));
        winrt::check_hresult(link->SetIconLocation(icons.c_str(), icon));
        winrt::check_hresult(link.as<IPersistFile>()->Save(path.c_str(), TRUE));
    };
    const auto a = dir / L"记事本 A.lnk", b = dir / L"记事本 B.lnk", c = dir / L"记事本 C.lnk", d = dir / L"记事本 D.lnk";
    save(a, 0);
    save(b, 0);
    CatalogSnapshot first;
    first.apps = {{L"记事本 A", a.wstring()}, {L"记事本 B", b.wstring()}};
    first.IndexIcons();
    CatalogBitmaps cached;
    cached.Remember(L"a32", a.wstring());
    cached.Remember(L"b32", b.wstring());
    cached.Remember(L"b64", b.wstring());
    IconImage before, after;
    Check(LoadShellImage(b.wstring(), 32, before), "read shortcut icon");
    auto layout = first;
    layout.pins.push_back(first.apps.front());
    layout.IndexIcons();
    int page = 0;
    const auto selected = first.apps[1].id;
    Check(RestoreLaunchpadSelection(layout.apps, selected, 2, page) == 1 && page == 0, "layout change keeps second search result selected");
    Check(cached.Expired(first, layout).empty(), "pinning keeps existing bitmaps");
    CatalogSnapshot custom;
    custom.IndexIcons({b.wstring()});
    Check(!custom.ShortcutsChanged({b.wstring()}), "unchanged pinned link outside Programs");

    save(c, 0);
    save(d, 0);
    save(b, 3);
    fs::last_write_time(b, fs::last_write_time(b) + std::chrono::seconds(2));
    Check(custom.ShortcutsChanged({b.wstring()}), "changed pinned link outside Programs");
    Check(LoadShellImage(b.wstring(), 32, after) && before.bgra != after.bgra, "same shortcut can change its icon");
    auto updated = layout;
    updated.apps.insert(updated.apps.begin(), CatalogApp{L"记事本 C", c.wstring()});
    updated.IndexIcons();
    TestStartSelection(first.apps[0], first.apps[1], updated.apps[0], {d.stem().wstring(), d.wstring()});
    Check(RestoreLaunchpadSelection(updated.apps, selected, 2, page) == 2 && page == 1, "selected app stays visible after moving to next page");
    Check(updated.IconChanged(layout, selected) && !updated.IconChanged(layout, a.wstring()), "invalidate only changed shortcut pixels");
    Check(cached.Expired(layout, updated) == std::vector<std::wstring>{L"b32", L"b64"}, "release all old sizes of changed shortcut");
    cached.Remember(L"b32", selected);
    auto removed = updated;
    removed.apps.pop_back();
    removed.IndexIcons();
    Check(RestoreLaunchpadSelection(removed.apps, selected, 2, page) == -1 && page == 0, "Enter cannot open another app after removal");
    Check(cached.Expired(updated, removed) == std::vector<std::wstring>{L"b32"}, "release removed shortcut bitmap");
    Check(fs::remove(a) && fs::remove(b) && fs::remove(c) && fs::remove(d) && fs::remove(dir), "remove test shortcuts");
}

void TestMoveSelection()
{
    int page = 0;
    Check(MoveSelection(-1, 1, 0, 0, 7, 5, page) == -1 && page == 0, "empty list has no selection");

    page = 1;
    Check(MoveSelection(-1, 1, 0, 50, 7, 5, page) == 35, "forward arrow from none selects first item of page");
    Check(MoveSelection(-1, -1, 0, 50, 7, 5, page) == 49, "backward arrow from none selects last item of page");

    page = 0;
    Check(MoveSelection(0, 1, 0, 50, 7, 5, page) == 1 && page == 0, "move right within row");
    Check(MoveSelection(1, 0, 1, 50, 7, 5, page) == 8 && page == 0, "move down within page");
    Check(MoveSelection(0, -1, 0, 50, 7, 5, page) == 0 && page == 0, "left edge on first page clamps");

    // Cross page boundary: col 6 row 1 (index 13) -> next page col 0 row 1 (35 + 7 = 42)
    Check(MoveSelection(13, 1, 0, 50, 7, 5, page) == 42 && page == 1, "right past last col advances to next page");
    // Cross back: col 0 row 1 on page 1 (index 42) -> prev page col 6 row 1 (index 13)
    Check(MoveSelection(42, -1, 0, 50, 7, 5, page) == 13 && page == 0, "left past first col returns to previous page");
    // Clamp on partial last page
    page = 1;
    Check(MoveSelection(48, 0, 1, 50, 7, 5, page) == 49 && page == 1, "moving down on partial last page clamps to last item");
}

void TestSettlePageDrag()
{
    Check(SettlePageDrag(0, 0, -0.5f, -2.0f) == 0, "empty page count settles to 0");
    Check(SettlePageDrag(1, 3, -0.20f, 0.0f) == 1, "small left drag snaps back");
    Check(SettlePageDrag(1, 3, 0.25f, 0.0f) == 1, "exactly 25% drag snaps back");
    Check(SettlePageDrag(1, 3, -0.26f, 0.0f) == 2, "left drag over 25% advances page");
    Check(SettlePageDrag(1, 3, 0.30f, 0.0f) == 0, "right drag over 25% goes to previous page");
    Check(SettlePageDrag(1, 3, -0.05f, -1.5f) == 2, "fast left fling advances page");
    Check(SettlePageDrag(1, 3, 0.05f, 1.5f) == 0, "fast right fling goes to previous page");
    Check(SettlePageDrag(0, 3, 0.8f, 2.0f) == 0, "clamps at first page");
    Check(SettlePageDrag(2, 3, -0.8f, -2.0f) == 2, "clamps at last page");
}

void TestPinDrop()
{
    const PinnedApp a{L"A", L"A.exe"}, b{L"B", L"B.exe"}, c{L"C", L"C.exe"};
    const std::vector<PinnedApp> preview{b, a, c};
    std::vector<PinnedApp> saved{a, b, c};
    Check(ApplyPinDrop(saved, preview, 0, 3, {}) && saved == std::vector<PinnedApp>{a, c, b}, "move the displayed pin across a preview");
    saved = {c, b, a};
    Check(ApplyPinDrop(saved, preview, 2, 1, {}) && saved == std::vector<PinnedApp>{b, c, a}, "use the displayed insertion anchor");
    saved = {a, c};
    Check(!ApplyPinDrop(saved, preview, 0, 3, {}) && saved == std::vector<PinnedApp>{a, c}, "no unrelated move for a preview-only pin");
    Check(!ApplyPinDrop(saved, preview, -1, 1, c) && saved == std::vector<PinnedApp>{a, c}, "skip duplicate drop");
    Check(!ApplyPinDrop(saved, preview, -1, 0, b) && saved == std::vector<PinnedApp>{a, c}, "skip missing insertion anchor");
    Check(!ApplyPinDrop(saved, preview, -1, 1, {}) && saved == std::vector<PinnedApp>{a, c}, "skip a task that has disappeared");
    const PinnedApp profile{L"Profile", L"A.exe", L"--profile-directory=Work"};
    Check(ApplyPinDrop(saved, preview, -1, 1, profile) && saved == std::vector<PinnedApp>{profile, a, c}, "keep different browser profiles");
    Check(UnpinMatchingPin(saved, 1, profile) && saved == std::vector<PinnedApp>{a, c}, "remove matching profile after reorder");
    std::vector<PinnedApp> full;
    full.reserve(64);
    for (int i = 0; i < 64; ++i)
        full.push_back({L"", std::to_wstring(i) + L".exe"});
    const auto original = full;
    Check(!ApplyPinDrop(full, original, -1, 0, a) && full == original, "full pin list keeps its last entry");
    full = original;
    Check(ApplyPinDrop(full, original, 63, 0, {}) && full.front() == original.back() && full.size() == 64, "move within a full list");
}

void TestTileMutations()
{
    std::vector<LaunchpadTile> tiles = {
        {L"app.a", L"A", false, {}},
        {L"app.b", L"B", false, {}},
        {L"app.c", L"C", false, {}},
        {L"app.d", L"D", false, {}},
    };

    Check(!ReorderTiles(tiles, 1, 1), "no-op reorder returns false");
    Check(!ReorderTiles(tiles, 0, 4), "out-of-range reorder returns false");
    Check(ReorderTiles(tiles, 0, 2), "forward reorder succeeds");
    Check(tiles[0].id == L"app.b" && tiles[1].id == L"app.c" && tiles[2].id == L"app.a" && tiles[3].id == L"app.d",
          "forward reorder places item at target index");
    Check(ReorderTiles(tiles, 3, 1), "backward reorder succeeds");
    Check(tiles[1].id == L"app.d" && tiles[2].id == L"app.c", "backward reorder shifts intermediate items");

    // Merge app.b (0) onto app.d (1) -> creates folder at index 0 after erasing 0
    Check(MergeIntoFolder(tiles, 0, 1, L"folder.1", L"New folder"), "merging two apps creates a folder");
    Check(tiles.size() == 3, "tile count decreases by 1 after merge");
    Check(tiles[0].folder && tiles[0].id == L"folder.1" && tiles[0].name == L"New folder", "created folder has expected id and name");
    Check(tiles[0].appIds.size() == 2 && tiles[0].appIds[0] == L"app.d" && tiles[0].appIds[1] == L"app.b", "created folder contains target then dragged app");

    // Merge app.a (2) into existing folder (0)
    Check(MergeIntoFolder(tiles, 2, 0, L"ignored", L"ignored"), "merging app into existing folder succeeds");
    Check(tiles.size() == 2 && tiles[0].appIds.size() == 3 && tiles[0].appIds[2] == L"app.a", "app is appended to existing folder");

    // Cannot merge a folder into another tile
    Check(!MergeIntoFolder(tiles, 0, 1, L"f2", L"F2"), "merging a folder is rejected");

    // Remove middle app from folder (still 2 apps -> remains folder)
    Check(RemoveFromFolder(tiles, 0, 1), "removing one of three apps succeeds");
    Check(tiles[0].folder && tiles[0].appIds.size() == 2, "folder with 2 apps remains a folder");

    // Remove another app -> dissolves back into single app tile
    Check(RemoveFromFolder(tiles, 0, 0), "removing down to 1 app succeeds");
    Check(!tiles[0].folder && tiles[0].id == L"app.a" && tiles[0].appIds.empty(), "folder with 1 remaining app dissolves into single app tile");
    Check(!RemoveFromFolder(tiles, 0, 0), "cannot remove from non-folder tile");
}

} // namespace

int main()
{
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    TestCatalogRefresh();
    winrt::uninit_apartment();
    TestGridLayout();
    TestPaging();
    TestPageIcons();
    TestAppSearch();
    TestMoveSelection();
    TestSettlePageDrag();
    TestTileMutations();
    TestPinDrop();

    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "PASS: launchpad_model_tests\n";
    return 0;
}
