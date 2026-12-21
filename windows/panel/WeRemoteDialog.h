#pragma once
#include <windows.h>
namespace tv::weremote {
constexpr UINT openTab = WM_APP + 76;
void mount(HWND owner);
void place(bool visible, int width);
bool ready();
bool enabled();
bool locked();
bool sharing();
bool canToggle();
void toggle();
bool dismissPanel();
bool restoreTray(UINT message);
bool handleKey(MSG& msg);
void unmount();
}
