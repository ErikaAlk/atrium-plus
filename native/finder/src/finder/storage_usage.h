#pragma once

#include <windows.h>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace finder_storage {

struct Usage {
    std::uint64_t bytes = 0;
    bool partial = false;
    bool available = false;
};

namespace detail {

inline std::wstring ExtendedPath(const std::wstring& path) {
    if (path.starts_with(LR"(\\?\)")) return path;
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error).lexically_normal();
    if (error || !absolute.is_absolute()) return {};
    const auto& name = absolute.make_preferred().native();
    if (name.starts_with(LR"(\\)")) return LR"(\\?\UNC\)" + name.substr(2);
    return LR"(\\?\)" + name;
}

using FileId = std::array<char, sizeof(FILE_ID_128)>;
struct FileIdHash {
    size_t operator()(const FileId& id) const noexcept {
        return std::hash<std::string_view>{}({id.data(), id.size()});
    }
};

struct Close {
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};

inline auto OpenMetadata(const std::wstring& path, DWORD access) {
    HANDLE handle = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL, nullptr);
    return std::unique_ptr<void, Close>(handle == INVALID_HANDLE_VALUE ? nullptr : handle);
}

constexpr DWORD remote = FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;

inline bool CanList(const std::wstring& directory) {
    const DWORD attrs = GetFileAttributesW(directory.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
           !(attrs & (remote | FILE_ATTRIBUTE_REPARSE_POINT));
}

} // namespace detail

inline Usage Measure(const std::wstring& path, std::stop_token stop) {
    if (path.empty() || stop.stop_requested()) return {};
    auto root = detail::ExtendedPath(path);
    if (root.empty() || !detail::CanList(root)) return {};
    Usage usage;
    std::vector<std::wstring> pending;
    pending.push_back(std::move(root));
    std::unordered_set<detail::FileId, detail::FileIdHash> counted;
    // 同一次扫描复用缓冲区。普通文件直接使用目录记录中的分配字节数。
    constexpr DWORD capacity = 64 * 1024;
    auto buffer = std::make_unique_for_overwrite<std::uint64_t[]>(capacity / sizeof(std::uint64_t));
    while (!pending.empty()) {
        if (stop.stop_requested()) return {};
        auto directory = std::move(pending.back());
        pending.pop_back();
        auto handle = detail::OpenMetadata(directory, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES);
        FILE_ATTRIBUTE_TAG_INFO info{};
        if (!handle || !GetFileInformationByHandleEx(handle.get(), FileAttributeTagInfo, &info, sizeof(info)) ||
            !(info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.FileAttributes & (detail::remote | FILE_ATTRIBUTE_REPARSE_POINT))) {
            if (!usage.available) return {};
            usage.partial = true;
            continue;
        }
        if (directory.back() != L'\\') directory += L'\\';
        while (!stop.stop_requested()) {
            if (!GetFileInformationByHandleEx(handle.get(), FileIdExtdDirectoryInfo, buffer.get(), capacity)) {
                if (GetLastError() == ERROR_NO_MORE_FILES) usage.available = true;
                else if (!usage.available) return {};
                else usage.partial = true;
                break;
            }
            usage.available = true;
            auto* entry = reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*>(buffer.get());
            for (;;) {
                if (stop.stop_requested()) return {};
                const std::wstring_view name(entry->FileName, entry->FileNameLength / sizeof(wchar_t));
                const DWORD attrs = entry->FileAttributes;
                if (name != L"." && name != L"..") {
                    if (attrs & detail::remote) {
                        usage.partial = true;
                    } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
                        // 联接和符号链接不属于本目录，其他重解析点可能由云盘托管。
                        if (!IsReparseTagNameSurrogate(entry->ReparsePointTag)) usage.partial = true;
                    } else if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
                        pending.emplace_back(directory).append(name);
                    } else {
                        detail::FileId id;
                        std::memcpy(id.data(), entry->FileId.Identifier, id.size());
                        // 不跨卷遍历。文件系统没有返回有效编号时不能合并这些文件。
                        if (id == detail::FileId{} || counted.insert(id).second) {
                            auto bytes = entry->AllocationSize.QuadPart;
                            if (attrs & (FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED)) {
                                auto file = detail::OpenMetadata(std::wstring(directory).append(name), FILE_READ_ATTRIBUTES);
                                FILE_COMPRESSION_INFO compression{};
                                if (file && GetFileInformationByHandleEx(file.get(), FileCompressionInfo, &compression, sizeof(compression)))
                                    bytes = compression.CompressedFileSize.QuadPart;
                                else bytes = -1;
                            }
                            if (bytes < 0) usage.partial = true;
                            else usage.bytes += static_cast<std::uint64_t>(bytes);
                        }
                    }
                }
                if (!entry->NextEntryOffset) break;
                entry = reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*>(
                    reinterpret_cast<const BYTE*>(entry) + entry->NextEntryOffset);
            }
        }
    }
    return stop.stop_requested() ? Usage{} : usage;
}

} // namespace finder_storage
