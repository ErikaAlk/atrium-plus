// 任务栏应用名称和托盘图标匹配使用的可执行文件版本信息。
#pragma once

#include <string>
#include <utility>

namespace atrium {

std::wstring TaskFileDescription(const std::wstring& path);
std::pair<std::wstring, std::wstring> TrayVersionNames(const std::wstring& path);

} // namespace atrium
