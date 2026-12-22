#include "Lock.h"
#include "Control.h"
#include "Enrollment.h"
#include "ProtectedFs.h"
#include "../../panel/WeRemoteIds.h"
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

void setupFields(HWND w) {
    const auto address = controller();
    SetDlgItemTextW(w, WR_SERVER, address.empty() ? L"directory.remote.weaccess.pro" : address.c_str());
    for (int id : {WR_SERVER, WR_CODE}) EnableWindow(GetDlgItem(w,id), address.empty());
    EnableWindow(GetDlgItem(w,WR_REMOVE), !address.empty() || lockEnabled());
    if (!address.empty()) SetDlgItemTextW(w, WR_CODE, L"");
    if (lockEnabled()) {
        SetDlgItemTextW(w, WR_STATUS, L"Accès actif. Pour changer le mot de passe, saisissez-le deux fois et validez.");
        SetDlgItemTextW(w, IDOK, L"Remplacer");
    }
}

INT_PTR CALLBACK settings(HWND w, UINT msg, WPARAM wp, LPARAM) {
    if (msg == WM_INITDIALOG) {
        for (int id : {WR_CODE, WR_PASSWORD, WR_REPEAT})
            SendDlgItemMessageW(w,id,EM_SETLIMITTEXT,64,0);
        SendDlgItemMessageW(w,WR_SERVER,EM_SETLIMITTEXT,259,0);
        setupFields(w);
        return TRUE;
    }
    if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(wp)==IDCANCEL)) {
        EndDialog(w,0);
        return TRUE;
    }
    if (msg != WM_COMMAND) return FALSE;
    auto error = [&](const wchar_t* text) -> INT_PTR {
        SetDlgItemTextW(w, WR_STATUS, text);
        return TRUE;
    };
    if (LOWORD(wp)==WR_REMOVE) {
        if (MessageBoxW(w,L"Arrêter l’accès à l’écran verrouillé et supprimer le certificat local ? Révoquez aussi sa fiche dans la console.",
                        L"WeRemote", MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES) return TRUE;
        if (!setEnabled(false) || !removeLockIdentity()) return error(L"Suppression incomplète. Révoquez la fiche dans la console.");
        EndDialog(w,0);
        return TRUE;
    }
    if (LOWORD(wp)!=IDOK) return FALSE;
    auto read = [&](int id) {
        wchar_t buf[261]{};
        int n = GetDlgItemTextW(w,id,buf,261);
        std::wstring out(buf,n);
        SecureZeroMemory(buf,sizeof buf);
        return out;
    };
    auto password = read(WR_PASSWORD), repeat = read(WR_REPEAT);
    bool alpha=false, digit=false, valid=password.size()>=14 && password.size()<=64 && password==repeat;
    for (wchar_t c : password) {
        valid &= c>=33 && c<=126;
        alpha |= (c>=L'a' && c<=L'z') || (c>=L'A' && c<=L'Z');
        digit |= c>=L'0' && c<=L'9';
    }
    SecureZeroMemory(repeat.data(),repeat.size()*sizeof(wchar_t));
    if (!valid || !alpha || !digit) {
        SecureZeroMemory(password.data(),password.size()*sizeof(wchar_t));
        return error(L"Vérifiez les deux mots de passe. Il faut 14 à 64 caractères ASCII, chiffres et lettres, sans espace.");
    }
    bool ready = !controller().empty();
    if (!ready) {
        auto server=read(WR_SERVER), code=read(WR_CODE);
        if (server.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.:")==server.npos &&
            code.size()==64 && code.find_first_not_of(L"0123456789abcdef")==code.npos) {
            ready=enroll(std::string(server.begin(),server.end()),std::string(code.begin(),code.end())).status==201;
        }
        SecureZeroMemory(code.data(),code.size()*sizeof(wchar_t));
    }
    for (int id : {WR_PASSWORD, WR_REPEAT, WR_CODE}) SetDlgItemTextW(w,id,L"");
    bool saved=ready && setEnabled(false) && respond(Action::Password,{},password).status==204 && hasPassword();
    SecureZeroMemory(password.data(),password.size()*sizeof(wchar_t));
    if (!ready) return error(L"Inscription refusée. Vérifiez le serveur et l’invitation dédiée à l’écran verrouillé.");
    if (!saved || !setEnabled(true)) {
        setupFields(w);
        return error(L"Accès suspendu. Vérifiez le contrôleur, attendez 20 secondes puis réessayez.");
    }
    EndDialog(w,0);
    return TRUE;
}
} // namespace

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
bool lockedConsole(DWORD session) {
    if (!session || session==0xffffffff || session!=WTSGetActiveConsoleSessionId()) return false;
    LPWSTR raw=nullptr;
    DWORD bytes=0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE,session,WTSSessionInfoEx,&raw,&bytes)) return false;
    const auto* info=reinterpret_cast<const WTSINFOEXW*>(raw);
    const bool locked=bytes>=sizeof(*info) && info->Level==1 &&
        info->Data.WTSInfoExLevel1.SessionState==WTSActive &&
        info->Data.WTSInfoExLevel1.UserName[0] &&
        info->Data.WTSInfoExLevel1.SessionFlags==WTS_SESSIONSTATE_LOCK;
    WTSFreeMemory(raw);
    return locked;
}

int configureLock(HINSTANCE instance) {
    if (!installedCopy() || !fs::isCurrentProcessElevated()) return 2;
    useLockIdentity();
    return DialogBoxParamW(instance,MAKEINTRESOURCEW(WR_LOCK),nullptr,settings,0)==0 ? 0 : 1;
}

// Invoked by the installed service for one locked console only. No local
// listener, CLI, shell commands, clipboard, audio or cached Windows password.
int lockHost() {
    DWORD session=0;
    if (!installedCopy() || fs::currentUserSidString()!=L"S-1-5-18" ||
        !ProcessIdToSessionId(GetCurrentProcessId(),&session) || !lockedConsole(session) || !lockEnabled()) return 2;
    useLockIdentity();
    if (!hasPassword()) return 2;
    HANDLE shutdown=OpenEventW(SYNCHRONIZE,FALSE,L"Global\\WeRemote.Lock.Stop");
    if (!shutdown) return 2;
    std::atomic_bool stop{false}, done{false};
    std::thread sharing;
    std::wstring active;
    while (WaitForSingleObject(shutdown,0)==WAIT_TIMEOUT && lockedConsole(session) && lockEnabled()) {
        auto result=respond(Action::Available);
        if (result.status!=204 || !lockedConsole(session) || !lockEnabled()) break;
        if (!result.request.empty()) {
            if (!result.control || result.state!=L"approved" || result.grant.empty()) break;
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
    respond(Action::Stop);
    return 0;
}
} // namespace tv::weremote
