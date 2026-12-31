#include "Lock.h"
#include "Control.h"
#include "Enrollment.h"
#include "ProtectedFs.h"
#include <wtsapi32.h>
#include <thread>

namespace tv::weremote {
namespace {
constexpr wchar_t enabledValue[] = L"Enabled";
bool setEnabled(bool value) {
    DWORD enabled = value;
    return RegSetKeyValueW(HKEY_LOCAL_MACHINE, lockProfile, enabledValue, REG_DWORD,
                           &enabled, sizeof enabled) == ERROR_SUCCESS;
}

} // namespace

std::wstring lockSetting(const wchar_t* name) {
    wchar_t text[65]{};
    DWORD size=sizeof text;
    if (RegGetValueW(HKEY_LOCAL_MACHINE,lockProfile,name,RRF_RT_REG_SZ,nullptr,text,&size)!=ERROR_SUCCESS) return {};
    std::wstring value(text);
    return value.size()==64 && value.find_first_not_of(L"0123456789abcdef")==value.npos ? value : L"";
}

bool installedCopy() {
    wchar_t current[MAX_PATH]{}, installed[MAX_PATH]{};
    DWORD size=sizeof installed;
    DWORD length=GetModuleFileNameW(nullptr,current,MAX_PATH);
    return length && length<MAX_PATH &&
        RegGetValueW(HKEY_LOCAL_MACHINE,L"Software\\WeRemote\\Install",L"Client",RRF_RT_REG_SZ,
                     nullptr,installed,&size)==ERROR_SUCCESS &&
        _wcsicmp(installed,current)==0 && fs::isTrustedServiceExecutable(current);
}

bool lockEnabled() {
    DWORD enabled=0, size=sizeof enabled;
    return RegGetValueW(HKEY_LOCAL_MACHINE,lockProfile,enabledValue,RRF_RT_REG_DWORD,
                        nullptr,&enabled,&size)==ERROR_SUCCESS && enabled==1;
}

// Do not treat UAC prompts or a signed-out desktop as a locked user session.
std::wstring consoleLogon(bool& locked) {
    DWORD session=0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(),&session) || !session ||
        session!=WTSGetActiveConsoleSessionId()) return {};
    LPWSTR raw=nullptr;
    DWORD bytes=0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE,session,WTSSessionInfoEx,&raw,&bytes) || !raw) return {};
    const auto* info=reinterpret_cast<const WTSINFOEXW*>(raw);
    std::wstring id;
    if (bytes>=sizeof(*info) && info->Level==1) {
        const auto& row=info->Data.WTSInfoExLevel1;
        if (row.SessionId==session && row.SessionState==WTSActive && row.UserName[0] &&
            row.LogonTime.QuadPart>0 && (row.SessionFlags==WTS_SESSIONSTATE_UNLOCK || row.SessionFlags==WTS_SESSIONSTATE_LOCK)) {
            locked=row.SessionFlags==WTS_SESSIONSTATE_LOCK;
            id=std::to_wstring(session)+L"-"+std::to_wstring(row.LogonTime.QuadPart);
        }
    }
    WTSFreeMemory(raw);
    return id;
}

static bool sessionState(DWORD session, LONG expected) {
    LPWSTR raw=nullptr;
    DWORD bytes=0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE,session,WTSSessionInfoEx,&raw,&bytes) || !raw) return false;
    const auto* info=reinterpret_cast<const WTSINFOEXW*>(raw);
    const bool matches=bytes>=sizeof(*info) && info->Level==1 &&
        info->Data.WTSInfoExLevel1.SessionState==WTSActive &&
        info->Data.WTSInfoExLevel1.UserName[0] &&
        info->Data.WTSInfoExLevel1.SessionFlags==expected;
    WTSFreeMemory(raw);
    return matches;
}

bool lockedConsole(DWORD session) {
    // The supervisor runs in session zero. Its child and the interactive
    // panel additionally bind each request to the same physical logon.
    return session && session!=0xffffffff && session==WTSGetActiveConsoleSessionId() &&
        sessionState(session,WTS_SESSIONSTATE_LOCK);
}

bool unlockedDesktop() {
    DWORD session=0;
    return ProcessIdToSessionId(GetCurrentProcessId(),&session) && session &&
        sessionState(session,WTS_SESSIONSTATE_UNLOCK);
}

int configureLock(const std::string& server, const std::string& parent) {
    if (!installedCopy() || !fs::isCurrentProcessElevated()) return 2;
    useLockIdentity();
    const bool remove=server.empty() && parent.empty();
    if (!remove && (server.empty() || server.size()>259 ||
        server.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.:")!=server.npos ||
        parent.size()!=64 || parent.find_first_not_of("0123456789abcdef")!=parent.npos)) return 2;
    const std::wstring target(server.begin(),server.end());
    const std::wstring prompt=remove ?
        L"Désactiver l’accès à l’écran verrouillé sur ce PC et supprimer le certificat du service ?" :
        L"Autoriser le déverrouillage à distance pour ce poste sur "+target+
        L" ?\n\nLe propriétaire de l’organisation devra utiliser le mot de passe WeRemote du poste, puis les identifiants Windows. Le partage continuera sur ce même bureau après déverrouillage.\n\nCela remplace toute association précédente de ce service.";
    if (MessageBoxW(nullptr,prompt.c_str(),L"WeRemote · Accès à distance",
                    MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING | MB_SETFOREGROUND)!=IDYES) return 1;
    if (!setEnabled(false) || !removeLockIdentity() ||
        (!remove && (!createLockIdentity(server,std::wstring(parent.begin(),parent.end())) || !setEnabled(true)))) {
        MessageBoxW(nullptr,L"Configuration incomplète. Vérifiez le service avant de réessayer.",L"WeRemote",MB_ICONERROR);
        return 2;
    }
    return 0;
}

// Invoked by the installed service for one locked console only. No local
// listener, CLI, shell commands, clipboard, audio or cached Windows password.
int lockHost() {
    DWORD session=0;
    if (!installedCopy() || fs::currentUserSidString()!=L"S-1-5-18" ||
        !ProcessIdToSessionId(GetCurrentProcessId(),&session) || !lockedConsole(session) || !lockEnabled()) return 2;
    useLockIdentity();
    const auto machineId=lockSetting(L"ServiceFingerprint");
    bool locked=false;
    const auto logon=consoleLogon(locked);
    if (machineId.empty() || logon.empty() || !locked) return 2;
    HANDLE shutdown=OpenEventW(SYNCHRONIZE,FALSE,L"Global\\WeRemote.Lock.Stop");
    if (!shutdown) return 2;
    std::atomic_bool stop{false}, done{false};
    std::thread sharing;
    std::wstring active;
    while (WaitForSingleObject(shutdown,0)==WAIT_TIMEOUT && lockedConsole(session) && lockEnabled()) {
        auto result=respond(Action::Available);
        if (result.status!=204 || consoleLogon(locked)!=logon || !locked || !lockEnabled()) break;
        if (!result.request.empty()) {
            if (!result.control || result.state!=L"approved" || result.grant!=machineId) break;
            if (!sharing.joinable()) {
                active=result.request;
                sharing=std::thread([&] { runControl(active,stop,{false,false,session}); done=true; });
            } else if (active!=result.request) break;
        } else if (sharing.joinable()) break;
        for (int i=0;i<20 && !done;++i) {
            if (WaitForSingleObject(shutdown,50)!=WAIT_TIMEOUT || !lockedConsole(session) || !lockEnabled()) {
                done=true;
                break;
            }
        }
        if (done) break;
    }
    stop=true;
    if (sharing.joinable()) sharing.join();
    CloseHandle(shutdown);
    // The interactive panel alone owns the presence lease.
    return 0;
}
} // namespace tv::weremote
