// 管理同一 Windows 会话的核心实例，在桌面接管前确认配置可读。
#pragma once

#include "settings_document.h"

#include <windows.h>
#include <winrt/base.h>

#include <optional>

namespace atrium {

struct CoreLaunchOptions;
inline constexpr wchar_t kHostClass[] = L"AtriumCoreHost";

winrt::handle AcquireInstanceMutex(int& exitCode);
std::optional<SettingsDocument> ReadStartupSettings();
std::optional<int> HandleLaunchCommand(const CoreLaunchOptions& launch);

} // namespace atrium
