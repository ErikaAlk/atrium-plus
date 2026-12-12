// 访达撤销删除时核对原文件与回收站项目的身份。
#pragma once
#include <windows.h>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace finder_trash {

struct Identity {
    FILE_ID_INFO id{};
    FILETIME created{};

    bool operator==(const Identity& other) const {
        return id.VolumeSerialNumber == other.id.VolumeSerialNumber &&
               std::memcmp(id.FileId.Identifier, other.id.FileId.Identifier, sizeof(id.FileId.Identifier)) == 0 &&
               CompareFileTime(&created, &other.created) == 0;
    }
};

// 打开链接本身。没有稳定文件编号时不能仅凭路径撤销。
inline std::optional<Identity> ReadIdentity(const std::wstring& path) {
    HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    Identity identity;
    const bool read = GetFileInformationByHandleEx(file, FileIdInfo, &identity.id, sizeof(identity.id)) &&
                      GetFileTime(file, &identity.created, nullptr, nullptr);
    CloseHandle(file);
    constexpr FILE_ID_128 empty{};
    if (!read || !std::memcmp(identity.id.FileId.Identifier, empty.Identifier, sizeof(empty.Identifier))) return {};
    return identity;
}

enum class Destination { Vacant, Original, Blocked };
enum class RestoreResult { Restored, Retry, Skip };

struct DeletedItem {
    std::wstring original;
    Identity identity;
    bool pending = false;

    bool Matches(const std::wstring& path) const { return ReadIdentity(path) == identity; }

    Destination Inspect() const {
        if (GetFileAttributesW(original.c_str()) == INVALID_FILE_ATTRIBUTES) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return Destination::Vacant;
            return Destination::Blocked;
        }
        return Matches(original) ? Destination::Original : Destination::Blocked;
    }

    bool CanRestore(const std::wstring& recycled) const {
        return !recycled.empty() && Matches(recycled) && Inspect() == Destination::Vacant;
    }

    RestoreResult AfterRestore(bool submitted, bool found, bool waiting) const {
        if (Inspect() == Destination::Original) {
            if (submitted) return RestoreResult::Restored;
            return pending && waiting ? RestoreResult::Retry : RestoreResult::Skip;
        }
        return found || waiting ? RestoreResult::Retry : RestoreResult::Skip;
    }
};

inline std::vector<DeletedItem> Capture(const std::vector<std::wstring>& paths) {
    std::vector<DeletedItem> items;
    items.reserve(paths.size());
    for (const auto& path : paths)
        if (auto id = ReadIdentity(path)) items.push_back({path, *id});
    return items;
}

} // namespace finder_trash
