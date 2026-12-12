// 核心把实际读到的设置与原始文本一起保留。解析后的默认值不能代表文件是否被改写。
#pragma once

#include "settings.h"

namespace atrium {

struct SettingsDocument {
    Settings settings;
    SettingsFileState state = SettingsFileState::Missing;
    double version = 0;
    std::wstring text;
};

SettingsDocument ReadSettingsDocument(const std::wstring& path);
SettingsDocument LoadSettingsDocument(const std::wstring& path, bool* backupOk = nullptr);
[[nodiscard]] bool SaveSettingsDocument(const std::wstring& path, const Settings& settings, SettingsDocument& file, std::wstring* error,
                                        const std::function<bool(const std::wstring&)>& backupCorrupt, bool* startupChanged);

} // namespace atrium
