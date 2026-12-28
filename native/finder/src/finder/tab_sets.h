#pragma once
#include <windows.h>
#include <string>
#include <vector>

struct SavedTab {
    std::wstring folder;
    int view;
    int location;
};
bool SaveTabSet(HWND owner, const std::vector<SavedTab>& tabs, int active);
bool OpenTabSet(HWND owner, std::vector<SavedTab>& tabs, int& active, int maxLocation);
