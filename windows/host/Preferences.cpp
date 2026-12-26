#include <windows.h>
#include <powrprof.h>
#include <wtsapi32.h>
#include "Json.h"
#include "I18n.h"
#include "SettingsStore.h"
#include "Tailnet.h"
#include "WinFs.h"

namespace tv {
namespace {
constexpr auto run = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr auto appUserKey = L"Software\\TailRemote";
constexpr auto configuredLoginVal = L"ConfiguredLoginItem";

struct UserHive {
    HKEY key = HKEY_CURRENT_USER;
    bool owned = false;
    ~UserHive() { if (owned && key) RegCloseKey(key); }
};

UserHive openActiveUserHive(REGSAM access) {
    UserHive out{};
    DWORD sessionId = WTSGetActiveConsoleSessionId();
    if (sessionId != 0xFFFFFFFF) {
        HANDLE tok = nullptr;
        if (WTSQueryUserToken(sessionId, &tok)) {
            if (ImpersonateLoggedOnUser(tok)) {
                HKEY userKey = nullptr;
                if (RegOpenCurrentUser(access, &userKey) == ERROR_SUCCESS && userKey) {
                    out.key = userKey;
                    out.owned = true;
                }
                RevertToSelf();
            }
            CloseHandle(tok);
        }
    }
    return out;
}

std::wstring read(const wchar_t* path, const wchar_t* field) {
    auto hive = openActiveUserHive(KEY_QUERY_VALUE);
    DWORD size = 0;
    if (RegGetValueW(hive.key, path, field, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS || size == 0 || size > 65536) return {};
    std::wstring value(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(hive.key, path, field, RRF_RT_REG_SZ, nullptr, value.data(), &size) != ERROR_SUCCESS) return {};
    value.resize(wcsnlen(value.c_str(), value.size()));
    return value;
}
bool save(const wchar_t* path, const wchar_t* field, const std::wstring& value, std::string* err = nullptr) {
    auto hive = openActiveUserHive(KEY_SET_VALUE | KEY_CREATE_SUB_KEY);
    if (RegSetKeyValueW(hive.key, path, field, REG_SZ, value.c_str(), DWORD((value.size() + 1) * sizeof(wchar_t))) != ERROR_SUCCESS) {
        if (err) *err = "Failed to save user preference";
        return false;
    }
    return true;
}
bool removeValue(const wchar_t* path, const wchar_t* field) {
    auto hive = openActiveUserHive(KEY_SET_VALUE);
    LSTATUS st = RegDeleteKeyValueW(hive.key, path, field);
    return st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND;
}
std::wstring loginCommand() {
    auto dir = executableDirectory();
    if (dir.empty()) return {};
    return L"\"" + fs::join(dir, L"TailRemote.exe") + L"\" --tray";
}
std::wstring weRemoteCommand() {
    // The portable file may have been renamed. Leave upstream's login item alone.
    std::wstring path(32768, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!n || n >= path.size()) return {};
    path.resize(n);
    return L"\"" + path + L"\" --tray";
}
void markLoginItemConfigured() {
    auto hive = openActiveUserHive(KEY_SET_VALUE | KEY_CREATE_SUB_KEY);
    DWORD one = 1;
    RegSetKeyValueW(hive.key, appUserKey, configuredLoginVal, REG_DWORD, &one, sizeof(one));
}
}
bool launchAtLogin() {
    auto cmd = loginCommand();
    return !cmd.empty() && _wcsicmp(read(run, L"TailRemote").c_str(), cmd.c_str()) == 0;
}
bool weRemoteLaunchAtLogin(bool migrateInstalledPath) {
    auto cmd = weRemoteCommand();
    const auto saved = read(run, L"WeRemote");
    if (cmd.empty() || saved.empty()) return false;
    if (_wcsicmp(saved.c_str(), cmd.c_str()) == 0) return true;
    // On the first launch after the MSI rename, carry over only an exact
    // WeRemote opt-in for the old executable in this installation directory.
    return migrateInstalledPath && _wcsicmp(saved.c_str(), loginCommand().c_str()) == 0 &&
           setWeRemoteLaunchAtLogin(true);
}
bool setWeRemoteLaunchAtLogin(bool enabled) {
    if (!enabled) return weRemoteLaunchAtLogin() && removeValue(run, L"WeRemote");
    auto cmd = weRemoteCommand();
    return !cmd.empty() && cmd.size() <= 260 && save(run, L"WeRemote", cmd);
}
void ensureDefaultLaunchAtLogin() {
    auto hive = openActiveUserHive(KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_CREATE_SUB_KEY);
    DWORD configured = 0, size = sizeof(configured);
    if (RegGetValueW(hive.key, appUserKey, configuredLoginVal, RRF_RT_REG_DWORD,
                     nullptr, &configured, &size) == ERROR_SUCCESS && configured != 0) {
        return;
    }
    auto cmd = loginCommand();
    if (cmd.empty()) return;
    if (launchAtLogin() || save(run, L"TailRemote", cmd)) {
        DWORD one = 1;
        RegSetKeyValueW(hive.key, appUserKey, configuredLoginVal, REG_DWORD, &one, sizeof(one));
    }
}
std::string deviceName() {
    wchar_t buffer[256]{};
    DWORD n = ARRAYSIZE(buffer);
    if (GetComputerNameExW(ComputerNameDnsHostname, buffer, &n) && n > 0)
        return i18n::toUtf8(std::wstring(buffer, n));
    n = ARRAYSIZE(buffer);
    if (GetComputerNameW(buffer, &n) && n > 0)
        return i18n::toUtf8(std::wstring(buffer, n));
    return "This PC";
}
std::string deviceType() {
    static const std::string cached = []() -> std::string {
        const POWER_PLATFORM_ROLE role = PowerDeterminePlatformRoleEx(POWER_PLATFORM_ROLE_V2);
        return (role == PlatformRoleMobile || role == PlatformRoleSlate) ? "laptop" : "desktop";
    }();
    return cached;
}
std::string resolvedLanguage() {
    return i18n::detectSystemLanguage();
}
std::string skippedUpdateVersion() {
    auto doc = settings::read();
    if (auto v = doc["skippedUpdateVersion"]; v.isString())
        return v.str();
    return {};
}
bool saveSettings(JsonVal settings, std::string* err) {
    if (auto login = settings["launchAtLogin"]; login.isBool()) {
        if (login.boolean()) {
            auto cmd = loginCommand();
            if (cmd.empty()) {
                if (err) *err = "Cannot resolve executable directory";
                return false;
            }
            if (!save(run, L"TailRemote", cmd, err)) return false;
        } else if (!removeValue(run, L"TailRemote")) {
            if (err) *err = "Could not disable login startup";
            return false;
        }
        markLoginItemConfigured();
    }
    auto skippedVal = settings["skippedUpdateVersion"];
    if (skippedVal.isString()) {
        if (!settings::update([&](MutJsonVal root) {
            auto v = skippedVal.str();
            if (v.empty()) root.erase("skippedUpdateVersion");
            else root.set("skippedUpdateVersion", v);
        }, err)) {
            return false;
        }
    }
    return true;
}
}
