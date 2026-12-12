// All installed apps, as the Windows start menu lists them (the shell's
// AppsFolder: Store apps and start menu shortcuts), and the apps pinned to the
// Windows start menu, in its order. Enumerated and iconified on a worker
// thread; the UI thread reads snapshots.
#pragma once

#include "icon_image.h"
#include "pinned_app.h"

#include <windows.h>

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace atrium {

struct StartPinGroup;

struct CatalogApp {
    std::wstring name;    // display name
    std::wstring id;      // parsing name inside AppsFolder (AUMID or known-folder path), or a shortcut's full path
    std::wstring aumid;   // System.AppUserModel.ID, may be empty
    std::wstring target;  // link target exe, may be empty
    std::wstring args;    // the link's arguments (a browser's --app=..., a profile)
    int64_t installed = 0; // when it came (FILETIME ticks): a package's install, a shortcut's creation; 0 unknown
    bool system = false;   // Windows' own (shipped with it or by Microsoft's packages), not an app the user installed
    int64_t shortcutModified = 0;
};

// A folder of the Windows start menu's All apps list (a folder of shortcuts under Start Menu\Programs,
// "Git", "7-Zip"), by its shown name, with its apps; Windows' own folders and uninstallers left out.
struct CatalogFolder {
    std::wstring name;
    std::vector<CatalogApp> apps;
    bool folder = true; // in StartPinGroups(): false for unnamed group (top-level tiles)
};

struct AppSearchKey {
    explicit AppSearchKey(const CatalogApp& app);
    std::wstring name, initials, id, target;
};

class AppQuery {
public:
    explicit AppQuery(const std::wstring& query);
    bool Matches(const AppSearchKey& key) const;

private:
    std::wstring folded_;
    bool initials_;
};

// 每次刷新完成后统一发布，面板在拖动期间可以继续使用原来的次序。
struct CatalogSnapshot {
    bool loaded = false, syncSucceeded = false;
    uint64_t appsRevision = 0;
    std::vector<CatalogApp> apps, pins;
    std::vector<CatalogFolder> pinGroups, folders;
    std::vector<AppSearchKey> search;
    std::vector<size_t> launchable;

    void IndexIcons(const std::vector<std::wstring>& shortcuts = {});
    bool ShortcutsChanged(const std::vector<std::wstring>& shortcuts) const;
    bool IconChanged(const CatalogSnapshot& previous, const std::wstring& id) const;
    bool ContainsIcon(const std::wstring& id) const { return iconSources_.contains(id); }

private:
    struct IconSource {
        std::wstring target, aumid;
        int64_t installed, modified;
        bool operator==(const IconSource&) const = default;
    };
    std::map<std::wstring, IconSource> iconSources_;
};

// 同一个应用可能已经在面板上绘制过多种尺寸的位图。
class CatalogBitmaps {
public:
    void Remember(const std::wstring& key, const std::wstring& id) { ids_.try_emplace(key, id); }
    std::vector<std::wstring> Expired(const CatalogSnapshot& previous, const CatalogSnapshot& next);

private:
    std::map<std::wstring, std::wstring> ids_;
};

enum class VisibleIconsOwner { Start, Launchpad };

class AppCatalog {
public:
    // Posts `readyMsg` to `notify` when the list or an icon becomes available.
    AppCatalog(HWND notify, UINT readyMsg);
    ~AppCatalog();
    AppCatalog(const AppCatalog&) = delete;
    AppCatalog& operator=(const AppCatalog&) = delete;

    void Refresh(bool forceLayout = false); // enumerate again (asynchronous)
    bool Loaded() const;
    std::shared_ptr<const CatalogSnapshot> Snapshot() const;
    std::vector<CatalogApp> Apps() const; // sorted by name (user locale)
    // Pinned to the Windows start menu (not the taskbar: those are the bar's pins).
    std::vector<CatalogApp> StartPins() const;
    // Windows 10 start menu groups/folders (empty on Windows 11).
    std::vector<CatalogFolder> StartPinGroups() const;
    bool StartMenuUsesXml() const;
    // The All apps list's folders holding two apps or more (read with the apps).
    std::vector<CatalogFolder> StartFolders() const;
    IconImage Icon(const std::wstring& id, int px); // empty until loaded
    // The start pins' icons at `px` are read after every refresh, so the start
    // menu's first opening shows them at once (requests for icons on screen go first).
    void PrefetchStartIcons(int px);
    // The apps of the start menu's own arrangement (start.json): read ahead and kept like the pins'.
    void SetStartIds(std::vector<std::wstring> ids);
    void SetVisibleIcons(VisibleIconsOwner owner, const std::vector<std::pair<std::wstring, int>>& icons);
    // 启动台只预取相邻页面，可见图标优先。
    void PrefetchIcons(const std::vector<std::wstring>& ids, int px);
    // Every one of these icons read (or found missing): asks for those not yet asked for.
    bool IconsReady(const std::vector<std::wstring>& ids, int px);

    static bool Launch(const CatalogApp& app);
    // Desktop apps only (a packaged app has no exe to elevate or to show): run elevated (the
    // UAC prompt), and the file to select in File Explorer (the exe, else the shortcut); empty: none.
    static bool LaunchAsAdmin(const CatalogApp& app);
    static std::wstring FileLocation(const CatalogApp& app);
    static PinnedApp PinFor(const CatalogApp& app);
    // Case-insensitive match of `query` against the name (and words in it), or the start of
    // its initials (NameInitials: "wx" finds 微信).
    static bool Matches(const CatalogApp& app, const std::wstring& query);
    // An app to show among apps (Launchpad): not an uninstaller, nor a shortcut to a document, a web
    // page, a help or a folder, nor one of the shell's own places.
    static bool IsLaunchable(const CatalogApp& app);

private:
    void Worker();
    HWND notify_;
    UINT msg_;
    HANDLE stopEvent_ = nullptr;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::shared_ptr<const CatalogSnapshot> snapshot_ = std::make_shared<CatalogSnapshot>();
    // Worker only: the exported layout and the layout file's time it is from.
    std::vector<std::pair<std::wstring, std::wstring>> layout_; // key (packagedAppId | desktopAppLink), value
    std::vector<StartPinGroup> xmlLayout_;
    FILETIME layoutTime_{};
    bool layoutLoaded_ = false;
    bool refresh_ = false, forceLayout_ = false, stop_ = false;
    int prefetchPx_ = 0;
    void QueuePrefetch(); // under mutex_
    void PruneIcons(const CatalogSnapshot* previous = nullptr); // under mutex_
    bool QueueIcon(const std::pair<std::wstring, int>& key, bool prefetch);
    bool RefreshStartLayout(bool force); // worker only; whether the layout was read again
    // Worker only: whether the apps may have changed since the last enumeration (start menu shortcuts
    // added, removed or edited, packages installed or removed for this user); clears the mark.
    bool TakeAppsChanged();
    void WatchApps();   // worker only: arms the watches below
    void UnwatchApps(); // worker only
    std::vector<CatalogApp> ResolveStartLayoutPins(const std::vector<CatalogApp>& apps, std::vector<CatalogFolder>& pinGroups) const;
    void RunRefresh(bool forceLayout);
    void RunIconJob(const std::pair<std::wstring, int>& job);
    std::deque<std::pair<std::wstring, int>> iconJobs_, prefetchJobs_;
    struct CachedIcon {
        IconImage image;
        uint64_t used = 0;
    };
    struct FailedIcon {
        unsigned attempts = 0;
        ULONGLONG time = 0;
    };
    std::map<std::pair<std::wstring, int>, CachedIcon> icons_;
    std::map<std::pair<std::wstring, int>, FailedIcon> failed_;
    std::set<std::pair<std::wstring, int>> requested_, foreground_;
    std::array<std::set<std::pair<std::wstring, int>>, 2> visibleIcons_;
    std::set<std::wstring> startIds_;
    uint64_t iconUse_ = 0;
    size_t iconBytes_ = 0;
    // Worker only: the start menu folders' and the user's packages' change notifications.
    std::vector<HANDLE> programsChanges_;
    HKEY packagesKey_ = nullptr;
    HANDLE packagesChange_ = nullptr;
    bool appsDirty_ = true;
    std::thread thread_;
};

// Internal helpers shared between app_catalog.cpp and start_pins.cpp.
std::wstring ExpandKnownEnvFolders(const std::wstring& value);
void CollectStartLinks(const std::wstring& dir, std::vector<std::pair<std::wstring, std::wstring>>& links, int depth = 0);
std::vector<CatalogFolder> ReadStartMenuFolders(const std::vector<CatalogApp>& apps);
bool IsSystemStartFolder(const std::wstring& foldedName);
bool IsToolStartFolder(const std::wstring& foldedName);
bool NotAnAppShortcut(const CatalogApp& app);

} // namespace atrium
