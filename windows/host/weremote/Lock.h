#pragma once
#include <windows.h>
#include <string>
namespace tv::weremote {
inline constexpr wchar_t lockProfile[] = L"Software\\WeRemote\\Lock";
bool installedCopy();
bool lockEnabled();
bool lockedConsole(DWORD session);
bool unlockedDesktop();
std::wstring consoleLogon(bool& locked);
std::wstring lockSetting(const wchar_t* name);
std::wstring lockArguments();
int configureLock(const std::string& server, const std::string& parent);
int lockHost();
void useLockIdentity();
bool removeLockIdentity();
bool createLockIdentity(const std::string& server, const std::wstring& parent);
}
