#pragma once
#include <windows.h>
#include <string>

int ChangeFinderAssociations(HKEY root, const std::wstring& executable, bool enable, bool verifyOnly);
int FinderAssociation(bool enable, bool verifyOnly = false);
