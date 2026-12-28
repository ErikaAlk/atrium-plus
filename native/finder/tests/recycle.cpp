#include "../src/finder/search_results.h"
#include <fstream>

namespace fs = std::filesystem;

int main() {
    const auto root = fs::current_path() / (L"finder-recycle-" + std::to_wstring(GetCurrentProcessId()));
    if (!fs::create_directory(root)) return 1;
    const auto first = (root / L"第一项.txt").native();
    const auto second = (root / L"第二项.txt").native();
    const auto moved = (root / L"已移动.txt").native();
    const auto renamed = (root / L"改名.txt").native();
    std::ofstream(first) << "one";
    std::ofstream(second) << "two";
    const search::Selection menu({first, second});
    if (!menu.Current() || !menu.TargetOf(first).identity || !menu.TargetOf(second).identity) return 2;
    fs::rename(first, moved);
    std::ofstream(first) << "new";
    const auto replacement = finder_trash::ReadIdentity(first);
    if (menu.Current() || menu.TargetOf(first).Rename(first, renamed) != ERROR_FILE_INVALID || fs::exists(renamed)) return 3;
    const auto changes = menu.AfterDelete(menu.paths);
    if (!changes.removed.empty() || changes.retained != search::Paths{second}) return 4;
    const auto deleted = menu.Restorable(changes.retained);
    if (deleted.size() != 2 || deleted[0].CanRestore(moved) || !deleted[1].pending) return 5;
    search::PendingDeletes pending;
    pending.Track(menu, changes.retained);
    search::Paths selected{second, moved};
    if (pending.Refresh(selected)) return 6;
    if (menu.TargetOf(second).Rename(second, renamed)) return 7;
    if (!pending.Refresh(selected) || selected != search::Paths{moved} || pending.Refresh(selected)) return 8;
    const finder_trash::RenamedItem undo{renamed, second, menu.TargetOf(second)};
    if (undo.Undo() || !menu.Unchanged(second)) return 9;
    if (menu.TargetOf(second).Rename(second, renamed)) return 10;
    fs::rename(renamed, second);
    std::ofstream(renamed) << "other";
    if (undo.Undo() != ERROR_FILE_INVALID || !fs::exists(renamed) || !menu.Unchanged(second)) return 11;
    if (!replacement || replacement != finder_trash::ReadIdentity(first)) return 12;
    fs::remove(first);
    if (!deleted[0].CanRestore(moved)) return 13;
    fs::rename(moved, first);
    if (deleted[0].AfterRestore(true, true, false) != finder_trash::RestoreResult::Restored) return 14;
    for (const auto& path : {first, second, renamed})
        if (!fs::remove(path)) return 15;
    return fs::remove(root) ? 0 : 16;
}
