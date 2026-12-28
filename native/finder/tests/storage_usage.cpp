#include "../src/finder/storage_usage.h"
#include <winioctl.h>
#include <cstdio>
#include <fstream>

namespace fs = std::filesystem;

static int CheckUsage(const fs::path& root) {
    const auto empty = finder_storage::Measure(root.native(), {});
    if (!empty.available || empty.partial || empty.bytes) return 2;
    if (finder_storage::Measure((root / L"不存在").native(), {}).available) return 3;
    std::stop_source cancelled;
    cancelled.request_stop();
    if (finder_storage::Measure(root.native(), cancelled.get_token()).available) return 4;

    const auto file = root / L"数据.bin";
    std::ofstream(file, std::ios::binary) << std::string(8193, 'x');
    if (fs::file_size(file) != 8193 || finder_storage::Measure(file.native(), {}).available) return 5;
    FILE_STANDARD_INFO standard{};
    {
        auto handle = finder_storage::detail::OpenMetadata(file.native(), FILE_READ_ATTRIBUTES);
        if (!handle || !GetFileInformationByHandleEx(handle.get(), FileStandardInfo, &standard, sizeof(standard))) return 6;
    }
    const auto allocated = static_cast<std::uint64_t>(standard.AllocationSize.QuadPart);
    auto matches = [&](std::uint64_t expected) {
        const auto result = finder_storage::Measure(root.native(), {});
        std::printf("expected=%llu actual=%llu available=%d partial=%d\n", expected, result.bytes, result.available, result.partial);
        return result.available && !result.partial && result.bytes == expected;
    };
    if (!allocated || !matches(allocated)) return 7;

    fs::path deep = root;
    while (deep.native().size() <= MAX_PATH + 20) {
        deep /= std::wstring(45, L'长');
        if (!fs::create_directory(deep)) return 8;
    }
    fs::create_hard_link(file, deep / L"另一个名称");
    if (!matches(allocated)) return 9;
    fs::copy_file(file, deep / L"独立副本");
    if (!matches(allocated * 2)) return 10;

    const auto sparse = root / L"稀疏文件";
    {
        std::unique_ptr<void, finder_storage::detail::Close> handle;
        auto raw = CreateFileW(sparse.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (raw == INVALID_HANDLE_VALUE) return 11;
        handle.reset(raw);
        DWORD returned = 0;
        if (!DeviceIoControl(handle.get(), FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr)) return 12;
        LARGE_INTEGER end{};
        end.QuadPart = 128ll * 1024 * 1024;
        if (!SetFilePointerEx(handle.get(), end, nullptr, FILE_BEGIN) || !SetEndOfFile(handle.get())) return 13;
    }
    DWORD high = 0;
    const DWORD low = GetCompressedFileSizeW(sparse.c_str(), &high);
    if (high || low >= fs::file_size(sparse) || !matches(allocated * 2 + low)) return 14;

    const auto link = root / L"指回根目录";
    if (CreateSymbolicLinkW(link.c_str(), root.c_str(), SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        if (finder_storage::Measure(link.native(), {}).available || !matches(allocated * 2 + low)) return 15;
        if (!fs::remove(link)) return 16;
    } else if (GetLastError() == ERROR_PRIVILEGE_NOT_HELD) {
        std::puts("未获得创建符号链接的权限，未验证链接。");
    } else return 17;

    const auto locked = root / L"独占目录";
    if (!fs::create_directory(locked)) return 18;
    auto raw = CreateFileW(locked.c_str(), FILE_LIST_DIRECTORY, 0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return 19;
    std::unique_ptr<void, finder_storage::detail::Close> lock(raw);
    const auto partial = finder_storage::Measure(root.native(), {});
    if (!partial.available || !partial.partial || partial.bytes != allocated * 2 + low) return 20;
    return 0;
}

int wmain() {
    const auto name = L"finder-storage-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    const fs::path root(finder_storage::detail::ExtendedPath((fs::current_path() / name).native()));
    if (root.empty() || !fs::create_directory(root)) return 1;
    const int result = CheckUsage(root);
    fs::remove_all(root);
    std::printf("Finder storage: %d\n", result);
    return result;
}
