// 访达在最小化前通过这条消息通知 Dock 显示动画首帧。
#pragma once

#include <windows.h>

inline UINT FinderWillMinimizeMessage()
{
    static const UINT kMessage = RegisterWindowMessageW(L"Atrium.Finder.WillMinimize");
    return kMessage;
}
