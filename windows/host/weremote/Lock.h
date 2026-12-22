#pragma once
#include <windows.h>
namespace tv::weremote {
inline constexpr wchar_t lockProfile[] = L"Software\\WeRemote\\Lock";
bool installedCopy();
bool lockEnabled();
bool lockedConsole(DWORD session);
int configureLock(HINSTANCE instance);
int lockHost();
void useLockIdentity();
bool removeLockIdentity();
}
