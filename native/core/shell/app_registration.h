// Atrium's Installed apps registry entry and Start menu shortcut.
#pragma once

#include <string>

namespace atrium {

inline constexpr wchar_t kAppId[] = L"Atrium.Desktop";

bool IsRegisteredApplication(const std::wstring& directory);
void RegisterStartShortcut(const std::wstring& programs, const std::wstring& directory, const std::wstring& previousDirectory);
// Development builds never register, including complete development packages.
void RegisterApplication(const std::wstring& directory);

} // namespace atrium
