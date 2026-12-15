#include "shell/app_version.h"

#include <windows.h>

#include <vector>

namespace atrium {
namespace {

struct Translation {
    WORD language, codepage;
};

// 任务栏按资源顺序查找全部语言，托盘匹配沿用首个语言。两者都检查英文 Unicode 和 ANSI 资源。
enum class Languages { First, All };

class AppVersion {
public:
    AppVersion(const std::wstring& path, Languages languages)
    {
        DWORD handle = 0;
        const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
        if (!size)
            return;
        data_.resize(size);
        if (!GetFileVersionInfoW(path.c_str(), 0, size, data_.data()))
            return;
        Translation* values = nullptr;
        UINT bytes = 0;
        if (VerQueryValueW(data_.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&values), &bytes) && values && bytes >= sizeof(Translation))
            translations_.assign(values, values + (languages == Languages::First ? 1 : bytes / sizeof(Translation)));
        translations_.insert(translations_.end(), {{0x0409, 0x04B0}, {0x0409, 0x04E4}});
    }

    std::wstring Text(const wchar_t* field) const
    {
        for (const auto& t : translations_) {
            wchar_t key[96];
            swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\%s", t.language, t.codepage, field);
            wchar_t* value = nullptr;
            UINT length = 0;
            if (VerQueryValueW(data_.data(), key, reinterpret_cast<void**>(&value), &length) && value && length > 1 && *value)
                return value;
        }
        return {};
    }

private:
    std::vector<BYTE> data_;
    std::vector<Translation> translations_;
};

} // namespace

std::wstring TaskFileDescription(const std::wstring& path) { return AppVersion(path, Languages::All).Text(L"FileDescription"); }

std::pair<std::wstring, std::wstring> TrayVersionNames(const std::wstring& path)
{
    const AppVersion version(path, Languages::First);
    return {version.Text(L"FileDescription"), version.Text(L"ProductName")};
}

} // namespace atrium
