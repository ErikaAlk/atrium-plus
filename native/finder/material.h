#pragma once
#include <windows.h>
#include <d2d1.h>
#include <vector>

namespace finder_material {
bool Enabled();
float Radius();
void Close();
void Draw(HWND window);
void Toolbar(const std::vector<D2D1_RECT_F>& shapes);
void ContentColor(D2D1_COLOR_F color);
IUnknown* Menu(HWND window, int margin, float radius);
void CloseMenu(HWND window);
}
