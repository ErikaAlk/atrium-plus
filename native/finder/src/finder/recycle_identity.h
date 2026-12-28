// 访达执行菜单命令、重命名和撤销时核对文件身份。
#pragma once
#include <windows.h>
#include <cstring>
#include <memory>
#include <optional>
#include <string>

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

inline std::optional<Identity> ReadIdentity(HANDLE file) {
    Identity identity;
    const bool read = GetFileInformationByHandleEx(file, FileIdInfo, &identity.id, sizeof(identity.id)) &&
                      GetFileTime(file, &identity.created, nullptr, nullptr);
    constexpr FILE_ID_128 empty{};
    if (!read || !std::memcmp(identity.id.FileId.Identifier, empty.Identifier, sizeof(empty.Identifier))) return {};
    return identity;
}

// 操作链接本身。检查和重命名共用打开的句柄，避免再次按路径打开同名替代文件。
inline HANDLE OpenTarget(const std::wstring& path, bool rename) {
    return CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | (rename ? DELETE : 0),
                       FILE_SHARE_READ | FILE_SHARE_WRITE | (rename ? 0 : FILE_SHARE_DELETE),
                       nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
}

inline std::optional<Identity> ReadIdentity(const std::wstring& path) {
    HANDLE file = OpenTarget(path, false);
    if (file == INVALID_HANDLE_VALUE) return {};
    auto identity = ReadIdentity(file);
    CloseHandle(file);
    return identity;
}

struct Target {
    std::optional<Identity> identity;
    std::optional<WIN32_FILE_ATTRIBUTE_DATA> attributes;

    static Target Capture(const std::wstring& path) {
        Target target;
        target.identity = ReadIdentity(path);
        // 部分共享目录只提供基础属性。它们允许正常操作，无法作为撤销依据。
        if (!target.identity) {
            WIN32_FILE_ATTRIBUTE_DATA data{};
            if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) target.attributes = data;
        }
        return target;
    }

    template<class Data>
    bool SameAttributes(const Data& data) const {
        return attributes && attributes->dwFileAttributes == data.dwFileAttributes &&
               attributes->nFileSizeHigh == data.nFileSizeHigh && attributes->nFileSizeLow == data.nFileSizeLow &&
               CompareFileTime(&attributes->ftCreationTime, &data.ftCreationTime) == 0 &&
               CompareFileTime(&attributes->ftLastWriteTime, &data.ftLastWriteTime) == 0;
    }

    bool Matches(const std::wstring& path) const {
        if (identity) return ReadIdentity(path) == identity;
        WIN32_FILE_ATTRIBUTE_DATA data{};
        return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) && SameAttributes(data);
    }

    bool Matches(HANDLE file) const {
        if (identity) return ReadIdentity(file) == identity;
        BY_HANDLE_FILE_INFORMATION data{};
        return GetFileInformationByHandle(file, &data) && SameAttributes(data);
    }

    DWORD Rename(const std::wstring& source, const std::wstring& destination) const {
        const auto bytes = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
        const auto length = static_cast<DWORD>(sizeof(FILE_RENAME_INFO) + bytes);
        auto storage = std::make_unique<BYTE[]>(length);
        auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.get());
        rename->ReplaceIfExists = FALSE;
        rename->FileNameLength = bytes;
        std::memcpy(rename->FileName, destination.c_str(), bytes);
        HANDLE file = OpenTarget(source, true);
        if (file == INVALID_HANDLE_VALUE) return GetLastError();
        DWORD error = ERROR_FILE_INVALID;
        if (Matches(file)) error = SetFileInformationByHandle(file, FileRenameInfo, rename, length) ? ERROR_SUCCESS : GetLastError();
        CloseHandle(file);
        return error;
    }
};

struct RenamedItem {
    std::wstring current, original;
    Target target;

    DWORD Undo() const {
        if (!target.identity) return ERROR_NOT_SUPPORTED;
        return target.Rename(current, original);
    }
};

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

} // namespace finder_trash
