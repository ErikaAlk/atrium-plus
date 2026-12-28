#pragma once

#include <windows.h>
#include <string>
#include <vector>
#include "../menu/context_menu.h"

namespace shelf {
enum Command { Add = 31000, Copy, Move, Clear, RemoveFirst };
const std::vector<std::wstring>& Paths();
size_t Revision();
const std::vector<std::wstring>& Batch();
void Cycle();
void RemoveBatch();
void Drag(HWND owner, bool all, bool keepCopies);
ctxmenu::Item Menu(const std::vector<std::wstring>& selection, const std::wstring& destination);
bool Handle(HWND owner, int command, const std::vector<std::wstring>& selection, const std::wstring& destination);
}
