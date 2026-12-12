#include "shell/app_catalog.h"

#include "log.h"
#include "shell/shell_icon.h"
#include "shell/start_layout.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <knownfolders.h>
#include <propsys.h>
#include <propkey.h>

#include <winrt/base.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Management.Deployment.h>

#include <algorithm>
#include <cwctype>
#include <string_view>

namespace atrium {

namespace {

constexpr size_t kIconBudget = 16 * 1024 * 1024;
constexpr size_t kIconCount = 512;

size_t PrefetchLimit(int px)
{
    return std::min(kIconCount / 2, kIconBudget / 2 / (size_t(px) * px * 4));
}

std::wstring Fold(const std::wstring& s)
{
    std::wstring out(s);
    if (!out.empty())
        LCMapStringEx(LOCALE_NAME_USER_DEFAULT, LCMAP_LOWERCASE, s.c_str(), int(s.size()), out.data(), int(out.size()), nullptr, nullptr, 0);
    return out;
}

std::wstring PropString(IShellItem2* item, const PROPERTYKEY& key)
{
    PWSTR v = nullptr;
    std::wstring s;
    if (SUCCEEDED(item->GetString(key, &v)) && v)
        s = v;
    CoTaskMemFree(v);
    return s;
}

std::vector<CatalogApp> Enumerate()
{
    std::vector<CatalogApp> apps;
    winrt::com_ptr<IShellItem> folder;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(folder.put()))))
        return apps;
    winrt::com_ptr<IEnumShellItems> items;
    if (FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(items.put()))))
        return apps;
    for (;;) {
        winrt::com_ptr<IShellItem> item;
        if (items->Next(1, item.put(), nullptr) != S_OK)
            break;
        CatalogApp app;
        PWSTR s = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &s)) && s)
            app.name = s;
        CoTaskMemFree(s);
        s = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &s)) && s)
            app.id = s;
        CoTaskMemFree(s);
        if (auto item2 = item.try_as<IShellItem2>()) {
            app.aumid = PropString(item2.get(), PKEY_AppUserModel_ID);
            app.target = PropString(item2.get(), PKEY_Link_TargetParsingPath);
            app.args = PropString(item2.get(), PKEY_Link_Arguments);
        }
        if (!app.name.empty() && !app.id.empty())
            apps.push_back(std::move(app));
    }
    std::ranges::sort(apps, [](const CatalogApp& a, const CatalogApp& b) {
        return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS, a.name.c_str(), int(a.name.size()), b.name.c_str(),
                               int(b.name.size()), nullptr, nullptr, 0) == CSTR_LESS_THAN;
    });
    return apps;
}

bool IsPath(const std::wstring& id) { return id.size() > 2 && id[1] == L':' && (id[2] == L'\\' || id[2] == L'/'); }

std::wstring ShellTarget(const std::wstring& id) { return IsPath(id) ? id : (id.starts_with(L"::{") ? L"shell:" : L"shell:AppsFolder\\") + id; }

constexpr const wchar_t* kMakers[] = {
    L"nvidia",  L"intel", L"realtek", L"dolby",      L"lenovo",    L"dell",        L"hp inc",
    L"hewlett", L"asus",  L"acer",    L"micro-star", L"synaptics", L"waves audio", L"elan",
};
constexpr const wchar_t* kHelperPackages[] = {
    L"microsoft.windowsfeedbackhub_",
    L"microsoft.gethelp_",
    L"microsoft.getstarted_",
    L"microsoft.windows.devhome_",
    L"microsoftcorporationii.quickassist_",
    L"microsoftcorporationii.microsoftfamily_",
    L"microsoft.powerautomatedesktop_",
    L"microsoft.xboxgamingoverlay_",
    L"microsoftwindows.client.",
};

bool ByMaker(const std::wstring& folded)
{
    return std::ranges::any_of(kMakers, [&](const wchar_t* m) { return folded.find(m) != std::wstring::npos; });
}

// The packages registered for this user: a key for each (its full name), so installing, updating or
// removing one adds or removes a key here.
constexpr wchar_t kPackagesKey[] = L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\Repository\\Packages";

void ArmPackagesWatch(HKEY key, HANDLE change)
{
    winrt::check_win32(RegNotifyChangeKeyValue(key, TRUE, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_THREAD_AGNOSTIC, change, TRUE));
}

int64_t Ticks(const FILETIME& t) { return int64_t((uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime); }

int64_t Created(const std::wstring& path, int64_t* modified = nullptr)
{
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa))
        return 0;
    if (modified)
        *modified = Ticks(fa.ftLastWriteTime);
    return Ticks(fa.ftCreationTime);
}

struct PackageInfo {
    int64_t installed = 0;
    bool system = false;
};

std::map<std::wstring, PackageInfo> CollectInstalledPackages()
{
    std::map<std::wstring, PackageInfo> packages;
    try {
        namespace Wam = winrt::Windows::ApplicationModel;
        winrt::Windows::Management::Deployment::PackageManager manager;
        for (const auto& package : manager.FindPackagesForUser(L"")) {
            const auto id = package.Id();
            const std::wstring publisher = Fold(std::wstring(id.Publisher()));
            const std::wstring family = Fold(std::wstring(id.FamilyName()));
            const bool system = package.SignatureKind() == Wam::PackageSignatureKind::System || ByMaker(publisher) ||
                                std::ranges::any_of(kHelperPackages, [&](const wchar_t* p) { return family.starts_with(p); });
            packages[family] = {package.InstalledDate().time_since_epoch().count(), system};
        }
    } catch (const winrt::hresult_error&) {
        Log(L"catalog: packages' install dates unavailable");
    }
    return packages;
}

struct ShortcutIndex {
    std::map<std::wstring, int64_t> byTarget;
    std::map<std::wstring, int64_t> byName;
    std::map<std::pair<std::wstring, std::wstring>, int64_t> modified;
    std::set<std::wstring> systemTargets;
    std::set<std::wstring> systemNames;
};

void RecordEarliest(std::map<std::wstring, int64_t>& m, const std::wstring& key, int64_t t)
{
    if (key.empty() || t == 0)
        return;
    auto [it, added] = m.try_emplace(key, t);
    if (!added)
        it->second = std::min(it->second, t);
}

bool IsSystemShortcutRelativePath(const std::wstring& within)
{
    const size_t slash = within.find(L'\\');
    if (slash == std::wstring::npos)
        return false;
    const std::wstring top = within.substr(0, slash);
    return IsSystemStartFolder(top) || IsToolStartFolder(top);
}

void IndexProgramsFolderLinks(const KNOWNFOLDERID& id, ShortcutIndex& index)
{
    PWSTR root = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &root)) || !root) {
        CoTaskMemFree(root);
        return;
    }
    std::vector<std::pair<std::wstring, std::wstring>> links;
    const std::wstring programs = root;
    CollectStartLinks(programs, links);
    CoTaskMemFree(root);
    for (const auto& [_, link] : links) {
        int64_t modified = 0;
        const int64_t t = Created(link, &modified);
        const std::wstring file = link.substr(link.find_last_of(L'\\') + 1);
        const std::wstring name = Fold(file.substr(0, file.size() - 4));
        const std::wstring within = Fold(link.substr(std::min(link.size(), programs.size() + 1)));
        const bool inSystem = IsSystemShortcutRelativePath(within);
        RecordEarliest(index.byName, name, t);
        if (inSystem)
            index.systemNames.insert(name);
        winrt::com_ptr<IShellLinkW> shell;
        wchar_t target[MAX_PATH] = {};
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(shell.put()))) &&
            SUCCEEDED(shell.as<IPersistFile>()->Load(link.c_str(), STGM_READ)) && SUCCEEDED(shell->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH))) {
            const std::wstring folded = Fold(ExpandKnownEnvFolders(target));
            index.modified[{folded, name}] = modified;
            RecordEarliest(index.byTarget, folded, t);
            if (inSystem)
                index.systemTargets.insert(folded);
        }
    }
}

std::wstring ProgramFilesVendor(const std::wstring& target)
{
    const size_t pf = target.find(L"\\program files");
    if (pf == std::wstring::npos)
        return {};
    const size_t afterRoot = target.find(L'\\', pf + 1);
    if (afterRoot == std::wstring::npos)
        return {};
    const size_t nextSlash = target.find(L'\\', afterRoot + 1);
    return target.substr(afterRoot, nextSlash - afterRoot);
}

void StampApp(CatalogApp& app, const std::map<std::wstring, PackageInfo>& packages, const ShortcutIndex& index, const std::wstring& windowsDir)
{
    const std::wstring& aumid = app.aumid.empty() ? app.id : app.aumid;
    if (const size_t bang = aumid.find(L'!'); bang != std::wstring::npos) {
        if (auto it = packages.find(Fold(aumid.substr(0, bang))); it != packages.end()) {
            app.installed = it->second.installed;
            app.system = it->second.system;
            return;
        }
    }
    const std::wstring target = Fold(app.target);
    const std::wstring id = Fold(app.id);
    const std::wstring exe = target.substr(target.find_last_of(L'\\') + 1);
    // File Explorer is Windows' own and everyday, as the Finder.
    app.system = (target.starts_with(windowsDir) && exe != L"explorer.exe") || index.systemTargets.contains(target) ||
                 index.systemNames.contains(Fold(app.name)) || (id.starts_with(L"microsoft.windows.") && id != L"microsoft.windows.explorer") ||
                 id.starts_with(L"::{") || ByMaker(ProgramFilesVendor(target));
    if (IsPath(app.id) && id.ends_with(L".lnk")) {
        app.installed = Created(app.id);
        return;
    }
    if (auto link = index.modified.find({target, Fold(app.name)}); link != index.modified.end())
        app.shortcutModified = link->second;
    if (auto it = index.byTarget.find(target); !app.target.empty() && it != index.byTarget.end())
        app.installed = it->second;
    else if (auto named = index.byName.find(Fold(app.name)); named != index.byName.end())
        app.installed = named->second;
    else
        app.installed = Created(app.target);
}

// When each app came, for Launchpad's order: a packaged app's package install date; a desktop app's start
// menu shortcut's creation (the installer made it), else its program's; 0 when unknown (Windows' own).
void StampInstalled(std::vector<CatalogApp>& apps)
{
    const std::map<std::wstring, PackageInfo> packages = CollectInstalledPackages();
    wchar_t windows[MAX_PATH] = {};
    GetWindowsDirectoryW(windows, MAX_PATH);
    const std::wstring windowsDir = Fold(std::wstring(windows) + L"\\");
    ShortcutIndex index;
    IndexProgramsFolderLinks(FOLDERID_CommonPrograms, index);
    IndexProgramsFolderLinks(FOLDERID_Programs, index);
    for (CatalogApp& app : apps)
        StampApp(app, packages, index, windowsDir);
}

} // namespace

void CatalogSnapshot::IndexIcons(const std::vector<std::wstring>& shortcuts)
{
    iconSources_.clear();
    auto add = [&](const CatalogApp& app) {
        auto [it, added] = iconSources_.try_emplace(app.id, app.target, app.aumid, app.installed, app.shortcutModified);
        if (added && IsPath(app.id))
            Created(app.id, &it->second.modified);
    };
    for (const auto& app : apps)
        add(app);
    for (const auto& app : pins)
        add(app);
    for (const auto& folder : folders)
        for (const auto& app : folder.apps)
            add(app);
    for (const auto& id : shortcuts)
        if (!iconSources_.contains(id))
            add(CatalogApp{.id = id});
}

bool CatalogSnapshot::ShortcutsChanged(const std::vector<std::wstring>& shortcuts) const
{
    for (const auto& id : shortcuts) {
        const auto known = iconSources_.find(id);
        int64_t modified = 0;
        Created(id, &modified);
        if (known == iconSources_.end() || known->second.modified != modified)
            return true;
    }
    return false;
}

bool CatalogSnapshot::IconChanged(const CatalogSnapshot& previous, const std::wstring& id) const
{
    const auto before = previous.iconSources_.find(id), after = iconSources_.find(id);
    if (before == previous.iconSources_.end())
        return after != iconSources_.end();
    return after == iconSources_.end() || before->second != after->second;
}

std::vector<std::wstring> CatalogBitmaps::Expired(const CatalogSnapshot& previous, const CatalogSnapshot& next)
{
    std::vector<std::wstring> removed;
    std::erase_if(ids_, [&](const auto& entry) {
        if (!next.IconChanged(previous, entry.second))
            return false;
        removed.push_back(entry.first);
        return true;
    });
    return removed;
}

bool AppCatalog::IsLaunchable(const CatalogApp& app)
{
    const std::wstring id = Fold(app.id), name = Fold(app.name);
    if (id.starts_with(L"http:") || id.starts_with(L"https:") || id.starts_with(L"::{") || id.starts_with(L"shell:"))
        return false;
    for (const wchar_t* ext : {L".url", L".txt", L".pdf", L".chm", L".htm", L".html", L".md", L".rtf", L".doc", L".docx", L".website"})
        if (id.ends_with(ext))
            return false;
    for (const wchar_t* word :
         {L"readme", L"read me", L"help", L"帮助", L"manual", L"手册", L"license", L"许可", L"website", L"官网", L"官方网站", L"release notes"})
        if (name.find(word) != std::wstring::npos)
            return false;
    return !NotAnAppShortcut(app);
}

AppCatalog::AppCatalog(HWND notify, UINT readyMsg) : notify_(notify), msg_(readyMsg), stopEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr)), refresh_(true)
{
    if (!stopEvent_)
        winrt::throw_last_error();
    thread_ = std::thread([this] { Worker(); });
}

AppCatalog::~AppCatalog()
{
    {
        std::lock_guard g(mutex_);
        stop_ = true;
    }
    if (stopEvent_)
        SetEvent(stopEvent_);
    cv_.notify_all();
    thread_.join();
    if (stopEvent_)
        CloseHandle(stopEvent_);
}

void AppCatalog::Refresh(bool forceLayout)
{
    {
        std::lock_guard g(mutex_);
        refresh_ = true;
        forceLayout_ |= forceLayout;
    }
    cv_.notify_all();
}

std::shared_ptr<const CatalogSnapshot> AppCatalog::Snapshot() const
{
    std::lock_guard g(mutex_);
    return snapshot_;
}

bool AppCatalog::Loaded() const { return Snapshot()->loaded; }
std::vector<CatalogApp> AppCatalog::Apps() const { return Snapshot()->apps; }
std::vector<CatalogApp> AppCatalog::StartPins() const { return Snapshot()->pins; }
std::vector<CatalogFolder> AppCatalog::StartPinGroups() const { return Snapshot()->pinGroups; }
std::vector<CatalogFolder> AppCatalog::StartFolders() const { return Snapshot()->folders; }

void AppCatalog::PrefetchStartIcons(int px)
{
    std::lock_guard g(mutex_);
    prefetchPx_ = std::clamp(px, 8, 512);
    QueuePrefetch();
}

void AppCatalog::SetStartIds(std::vector<std::wstring> ids)
{
    std::lock_guard g(mutex_);
    startIds_ = std::set<std::wstring>(ids.begin(), ids.end());
    QueuePrefetch();
}

void AppCatalog::QueuePrefetch()
{
    if (prefetchPx_ <= 0)
        return;
    size_t remaining = PrefetchLimit(prefetchPx_);
    auto queue = [&](const std::wstring& id) {
        if (!remaining)
            return;
        --remaining;
        auto key = std::make_pair(id, prefetchPx_);
        if (!icons_.contains(key))
            QueueIcon(key, true);
    };
    for (const std::wstring& id : startIds_)
        queue(id);
    for (const CatalogApp& app : snapshot_->pins)
        if (!startIds_.contains(app.id))
            queue(app.id);
    cv_.notify_all();
}

IconImage AppCatalog::Icon(const std::wstring& id, int px)
{
    px = std::clamp(px, 8, 512);
    std::lock_guard g(mutex_);
    auto key = std::make_pair(id, px);
    if (auto it = icons_.find(key); it != icons_.end()) {
        it->second.used = ++iconUse_;
        return it->second.image;
    }
    if (QueueIcon(key, false))
        cv_.notify_one();
    return {};
}

bool AppCatalog::QueueIcon(const std::pair<std::wstring, int>& key, bool prefetch)
{
    if (requested_.contains(key)) {
        // 已开始读取时只补上完成通知，队列中的任务则优先读取。
        if (!prefetch && foreground_.insert(key).second) {
            if (auto it = std::ranges::find(prefetchJobs_, key); it != prefetchJobs_.end()) {
                prefetchJobs_.erase(it);
                iconJobs_.push_back(key);
            }
        }
        return false;
    }
    if (auto it = failed_.find(key); it != failed_.end()) {
        const ULONGLONG delay = it->second.attempts >= 3 ? 60000 : 2000;
        if (GetTickCount64() - it->second.time < delay)
            return false;
    }
    requested_.insert(key);
    if (prefetch)
        prefetchJobs_.push_back(key);
    else {
        foreground_.insert(key);
        iconJobs_.push_back(key);
    }
    return true;
}

void AppCatalog::PrefetchIcons(const std::vector<std::wstring>& ids, int px)
{
    px = std::clamp(px, 8, 512);
    std::lock_guard g(mutex_);
    const size_t count = std::min(ids.size(), PrefetchLimit(px));
    for (size_t i = 0; i < count; ++i) {
        auto key = std::make_pair(ids[i], px);
        if (!icons_.contains(key))
            QueueIcon(key, true);
    }
    cv_.notify_all();
}

bool AppCatalog::IconsReady(const std::vector<std::wstring>& ids, int px)
{
    px = std::clamp(px, 8, 512);
    std::lock_guard g(mutex_);
    bool ready = true, asked = false;
    for (const std::wstring& id : ids) {
        auto key = std::make_pair(id, px);
        if (icons_.contains(key))
            continue;
        if (auto it = failed_.find(key); it != failed_.end() && !requested_.contains(key) && it->second.attempts >= 1)
            continue; // no icon to wait for: its quiet square
        ready = false;
        asked |= QueueIcon(key, false);
    }
    if (asked)
        cv_.notify_all();
    return ready;
}

void AppCatalog::SetVisibleIcons(VisibleIconsOwner owner, const std::vector<std::pair<std::wstring, int>>& icons)
{
    std::lock_guard g(mutex_);
    auto& slot = visibleIcons_[size_t(owner)];
    slot.clear();
    slot.insert(icons.begin(), icons.end());
    PruneIcons();
}

void AppCatalog::PruneIcons(const CatalogSnapshot* previous)
{
    auto protectedIcon = [&](const auto& key) {
        return visibleIcons_[0].contains(key) || visibleIcons_[1].contains(key);
    };
    if (previous) {
        std::erase_if(prefetchJobs_, [&](const auto& key) {
            if (snapshot_->ContainsIcon(key.first) || startIds_.contains(key.first) || protectedIcon(key))
                return false;
            requested_.erase(key);
            return true;
        });
        std::erase_if(icons_, [&](const auto& entry) {
            const auto& id = entry.first.first;
            if (!snapshot_->IconChanged(*previous, id) && (snapshot_->ContainsIcon(id) || startIds_.contains(id) || protectedIcon(entry.first)))
                return false;
            iconBytes_ -= entry.second.image.bgra.size();
            return true;
        });
    }
    while (iconBytes_ > kIconBudget || icons_.size() > kIconCount) {
        auto victim = icons_.end();
        for (auto it = icons_.begin(); it != icons_.end(); ++it)
            if (!protectedIcon(it->first) && (victim == icons_.end() || it->second.used < victim->second.used))
                victim = it;
        if (victim == icons_.end())
            break;
        iconBytes_ -= victim->second.image.bgra.size();
        icons_.erase(victim);
    }
    while (failed_.size() > 512) {
        auto victim = std::ranges::min_element(failed_, [](const auto& a, const auto& b) { return a.second.time < b.second.time; });
        failed_.erase(victim);
    }
}

void AppCatalog::WatchApps()
{
    for (const KNOWNFOLDERID* id : {&FOLDERID_Programs, &FOLDERID_CommonPrograms}) {
        PWSTR path = nullptr;
        const HRESULT hr = SHGetKnownFolderPath(*id, KF_FLAG_DEFAULT, nullptr, &path);
        const std::wstring folder = SUCCEEDED(hr) ? path : L"";
        CoTaskMemFree(path);
        winrt::check_hresult(hr);
        const HANDLE change =
            FindFirstChangeNotificationW(folder.c_str(), TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
        if (change == INVALID_HANDLE_VALUE)
            winrt::throw_last_error();
        programsChanges_.push_back(change);
    }
    winrt::check_win32(RegOpenKeyExW(HKEY_CURRENT_USER, kPackagesKey, 0, KEY_NOTIFY, &packagesKey_));
    packagesChange_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!packagesChange_)
        winrt::throw_last_error();
    ArmPackagesWatch(packagesKey_, packagesChange_);
}

void AppCatalog::UnwatchApps()
{
    for (HANDLE change : programsChanges_)
        FindCloseChangeNotification(change);
    programsChanges_.clear();
    if (packagesKey_)
        RegCloseKey(packagesKey_);
    if (packagesChange_)
        CloseHandle(packagesChange_);
    packagesKey_ = nullptr;
    packagesChange_ = nullptr;
}

bool AppCatalog::TakeAppsChanged()
{
    // Armed again before the enumeration: what changes while it runs marks the next refresh.
    bool changed = std::exchange(appsDirty_, false);
    for (HANDLE change : programsChanges_)
        if (WaitForSingleObject(change, 0) == WAIT_OBJECT_0) {
            changed = true;
            if (!FindNextChangeNotification(change))
                winrt::throw_last_error();
        }
    if (WaitForSingleObject(packagesChange_, 0) == WAIT_OBJECT_0) {
        changed = true;
        ArmPackagesWatch(packagesKey_, packagesChange_);
    }
    return changed;
}

void AppCatalog::RunRefresh(bool forceLayout)
{
    const bool appsChanged = TakeAppsChanged();
    const bool layoutChanged = RefreshStartLayout(forceLayout);
    const auto previous = Snapshot();
    // 用户固定的快捷方式可能位于开始菜单的监视目录之外。文件属性只在后台读取。
    std::vector<std::wstring> shortcuts;
    {
        std::lock_guard g(mutex_);
        for (const auto& id : startIds_)
            if (IsPath(id) && IsLink(id))
                shortcuts.push_back(id);
    }
    // Nothing installed, removed or pinned since the last time: the lists stand. A forced read
    // (syncing from Windows) is answered all the same, the start menu waits for it.
    if (!appsChanged && !layoutChanged && !forceLayout && !previous->ShortcutsChanged(shortcuts))
        return;
    auto next = std::make_shared<CatalogSnapshot>();
    if (appsChanged) {
        const ULONGLONG t0 = GetTickCount64();
        next->appsRevision = previous->appsRevision + 1;
        next->apps = Enumerate();
        StampInstalled(next->apps);
        next->search.reserve(next->apps.size());
        next->launchable.reserve(next->apps.size());
        for (const auto& app : next->apps) {
            if (IsLaunchable(app))
                next->launchable.push_back(next->search.size());
            next->search.emplace_back(app);
        }
        std::ranges::stable_sort(next->launchable, {}, [&](size_t i) { return next->apps[i].installed; });
        Log(L"catalog: %zu apps in %llu ms", next->apps.size(), GetTickCount64() - t0);
        next->folders = ReadStartMenuFolders(next->apps);
    } else {
        *next = *previous;
    }
    next->pins = ResolveStartLayoutPins(next->apps, next->pinGroups);
    next->loaded = true;
    // 消息到达前可能已经发生下一次普通刷新，保留最近一次手动同步的结果。
    next->syncSucceeded = forceLayout ? layoutChanged : previous->syncSucceeded;
    next->IndexIcons(shortcuts);
    {
        std::lock_guard g(mutex_);
        snapshot_ = std::move(next);
        std::erase_if(failed_, [&](const auto& entry) { return snapshot_->IconChanged(*previous, entry.first.first); });
        PruneIcons(previous.get());
        QueuePrefetch();
    }
    PostMessageW(notify_, msg_, 0, forceLayout ? 1 : 0);
}

void AppCatalog::RunIconJob(const std::pair<std::wstring, int>& job)
{
    IconImage img;
    LoadShellImage(ShellTarget(job.first), job.second, img);
    bool notify = false;
    {
        std::lock_guard g(mutex_);
        requested_.erase(job);
        notify = foreground_.erase(job) != 0;
        if (!img.Empty()) {
            iconBytes_ += img.bgra.size();
            icons_[job] = {std::move(img), ++iconUse_};
            failed_.erase(job);
        } else {
            auto& failure = failed_[job];
            ++failure.attempts;
            failure.time = GetTickCount64();
        }
        PruneIcons();
    }
    if (notify)
        PostMessageW(notify_, msg_, 1, 0);
}

void AppCatalog::Worker()
{
    // STA: shell item image factories of some handlers need it.
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    WatchApps();
    for (;;) {
        bool refresh = false, forceLayout = false;
        std::pair<std::wstring, int> job;
        {
            std::unique_lock g(mutex_);
            cv_.wait(g, [&] { return stop_ || refresh_ || !iconJobs_.empty() || !prefetchJobs_.empty(); });
            if (stop_)
                break;
            if (!iconJobs_.empty()) {
                // Icons before a refresh (it takes about a second); newest
                // requests first: they are what is on screen now.
                job = std::move(iconJobs_.back());
                iconJobs_.pop_back();
            } else if (refresh_) {
                refresh = true;
                refresh_ = false;
                forceLayout = forceLayout_;
                forceLayout_ = false;
            } else {
                job = std::move(prefetchJobs_.front());
                prefetchJobs_.pop_front();
            }
        }
        if (refresh)
            RunRefresh(forceLayout);
        else
            RunIconJob(job);
    }
    UnwatchApps();
    winrt::uninit_apartment();
}

bool AppCatalog::Launch(const CatalogApp& app)
{
    std::wstring path = ShellTarget(app.id);
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    sei.lpFile = path.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        Log(L"catalog: launch of %s failed (%lu)", app.id.c_str(), GetLastError());
        return false;
    }
    Log(L"catalog: launched %s", app.id.c_str());
    return true;
}

std::wstring AppCatalog::FileLocation(const CatalogApp& app)
{
    for (const std::wstring& file : {app.target, IsPath(app.id) ? app.id : std::wstring()})
        if (!file.empty() && GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES)
            return file;
    return {};
}

bool AppCatalog::LaunchAsAdmin(const CatalogApp& app)
{
    // The shortcut keeps its arguments and working folder; without one, the exe with the link's arguments.
    const bool link = IsPath(app.id) && GetFileAttributesW(app.id.c_str()) != INVALID_FILE_ATTRIBUTES;
    const std::wstring file = link ? app.id : app.target;
    if (file.empty() || GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES)
        return false;
    const std::wstring dir = link ? std::wstring() : file.substr(0, file.find_last_of(L"\\/"));
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"runas";
    sei.lpFile = file.c_str();
    sei.lpParameters = link || app.args.empty() ? nullptr : app.args.c_str();
    sei.lpDirectory = dir.empty() ? nullptr : dir.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        const DWORD error = GetLastError();
        if (error != ERROR_CANCELLED) // the user said no at the prompt
            Log(L"catalog: elevated launch of %s failed (%lu)", file.c_str(), error);
        return false;
    }
    Log(L"catalog: launched %s as administrator", file.c_str());
    return true;
}

PinnedApp AppCatalog::PinFor(const CatalogApp& app)
{
    PinnedApp p;
    p.name = app.name;
    // Desktop apps pin by their exe so the pin matches their windows; the rest
    // by the AppsFolder id, which also starts them (shell:AppsFolder\<id>).
    std::wstring lower = app.target;
    for (auto& c : lower)
        c = wchar_t(towlower(c));
    if (!app.target.empty() && lower.size() > 4 && lower.substr(lower.size() - 4) == L".exe") {
        p.path = app.target;
        p.args = app.args;
    } else if (IsPath(app.id))
        p.path = app.id; // a shortcut outside the catalog
    else
        p.aumid = !app.aumid.empty() ? app.aumid : app.id;
    return p;
}

AppSearchKey::AppSearchKey(const CatalogApp& app) : name(Fold(app.name)), initials(NameInitials(app.name))
{
    auto tail = [](const std::wstring& s) {
        size_t p = s.find_last_of(L"\\/");
        return p == std::wstring::npos ? s : s.substr(p + 1);
    };
    id = Fold(tail(app.id));
    target = Fold(tail(app.target));
}

AppQuery::AppQuery(const std::wstring& query)
    : folded_(Fold(query)), initials_(std::ranges::all_of(folded_, [](wchar_t c) { return c < 128 && iswalnum(c); }))
{
}

bool AppQuery::Matches(const AppSearchKey& key) const
{
    return key.name.find(folded_) != std::wstring::npos || (initials_ && key.initials.starts_with(folded_)) ||
           (folded_.size() >= 3 && (key.id.find(folded_) != std::wstring::npos || key.target.find(folded_) != std::wstring::npos));
}

bool AppCatalog::Matches(const CatalogApp& app, const std::wstring& query)
{
    return AppQuery(query).Matches(AppSearchKey(app));
}

} // namespace atrium
