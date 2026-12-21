#include "PanelInternal.h"
#include "WeRemoteDialog.h"
#include "WeRemoteIds.h"
#include "weremote/Enrollment.h"
#include "weremote/Control.h"
#include "DirectNetwork.h"
#include <thread>

namespace tv::weremote {
namespace {
constexpr UINT trayMessage = WM_APP + 74, reopen = WM_APP + 75;
constexpr UINT completed = WM_APP + 73;
constexpr UINT_PTR heartbeat = 1;

std::wstring field(HWND window, int id) {
    wchar_t buffer[272]{};
    const int size = GetDlgItemTextW(window, id, buffer, ARRAYSIZE(buffer));
    std::wstring value(buffer, size);
    SecureZeroMemory(buffer, sizeof(buffer));
    value.erase(0, value.find_first_not_of(L" \r\n\t"));
    if (!value.empty()) value.erase(value.find_last_not_of(L" \r\n\t") + 1);
    return value;
}

struct Dialog {
    HWND window{};
    bool registered{}, online{}, closing{}, accepted{};
    std::wstring request;
    std::thread worker, sharing;
    std::atomic_bool stop{true};
    bool control{}, confirming{};
    Permissions granted{};
    std::wstring passcode;
    ULONGLONG codeDeadline{};

    void clearPasscode() {
        confirming = false;
        codeDeadline = 0;
        text(WR_PASSCODE, L"");
        if (!passcode.empty()) SecureZeroMemory(passcode.data(), passcode.size() * sizeof(wchar_t));
        passcode.clear();
    }

    void endControl() {
        stop = true;
        if (sharing.joinable()) {
            SetWindowPos(window, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            sharing.join();
        }
    }

    void beginControl() {
        restore();
        SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        stop = false;
        sharing = std::thread([this, id = request, permissions = granted] {
            runControl(id, stop, permissions);
            stop = true;
        });
    }
    Action action{};
    Result result;
    NOTIFYICONDATAW icon{};
    bool inTray{}, dismissAfter{};
    HFONT heading{};
    UINT taskbar = RegisterWindowMessageW(L"TaskbarCreated");

    void restore() {
        ShowWindow(window, SW_RESTORE);
        SetForegroundWindow(window);
    }

    void tray(bool add) {
        if (inTray == add) return;
        inTray = Shell_NotifyIconW(add ? NIM_ADD : NIM_DELETE, &icon) && add;
    }

    void dismiss() {
        stop = true;
        if (!online && !(worker.joinable() && action == Action::Available)) {
            close();
            return;
        }
        // Never silently accept a request or leave an approval hidden.
        if (!request.empty()) {
            if (worker.joinable()) { dismissAfter = true; return; }
            start(Action::Decline);
        }
        tray(true);
        ShowWindow(window, inTray ? SW_HIDE : SW_SHOWMINNOACTIVE);
    }

    void menu() {
        HMENU popup = CreatePopupMenu();
        if (!popup) return;
        AppendMenuW(popup, MF_STRING, 1, L"Ouvrir WeRemote");
        AppendMenuW(popup, MF_STRING, 2, L"Arrêter et quitter WeRemote");
        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(window);
        auto cmd = TrackPopupMenu(popup, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, window, nullptr);
        DestroyMenu(popup);
        if (cmd == 1) restore();
        if (cmd == 2) close();
    }

    void colors() {
        panel_ui::initThemeColors();
        BOOL dark = panel_ui::theme.darkMode;
        DwmSetWindowAttribute(window, 20, &dark, sizeof dark);
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }

    void button(const DRAWITEMSTRUCT& b) {
        const auto& t = panel_ui::theme;
        bool primary = b.CtlID == WR_ALLOW || b.CtlID == WR_ENROLL ||
                       (b.CtlID == WR_ONLINE && !online);
        bool disabled = (b.itemState & ODS_DISABLED) != 0;
        bool down = (b.itemState & ODS_SELECTED) != 0;
        auto dc = b.hDC;
        RECT r = b.rcItem;
        int saved = SaveDC(dc);
        FillRect(dc, &r, t.surfaceBrush);
        SelectObject(dc, GetStockObject(DC_BRUSH));
        SelectObject(dc, GetStockObject(DC_PEN));
        auto fill = disabled ? t.segTrack : primary ? (down ? t.accentHover : t.accent) : (down ? t.tint : t.card);
        SetDCBrushColor(dc, fill);
        SetDCPenColor(dc, primary && !disabled ? fill : t.line);
        int radius = (r.bottom - r.top) / 2;
        RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, disabled ? t.muted : primary ? t.accentText : t.ink);
        wchar_t label[96]{};
        GetWindowTextW(b.hwndItem, label, ARRAYSIZE(label));
        DrawTextW(dc, label, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (b.itemState & ODS_FOCUS) {
            InflateRect(&r, -4, -4);
            DrawFocusRect(dc, &r);
        }
        RestoreDC(dc, saved);
    }


    void text(int id, const wchar_t* value) { SetDlgItemTextW(window, id, value); }
    void visible(int id, bool show) { ShowWindow(GetDlgItem(window, id), show ? SW_SHOW : SW_HIDE); }
    void enable(int id, bool on) { EnableWindow(GetDlgItem(window, id), on); }

    void resetRequest() {
        endControl();
        clearPasscode();
        granted = {};
        for (auto id : {WR_AUDIO, WR_CLIPBOARD}) CheckDlgButton(window, id, BST_UNCHECKED);
        control = false;
        request.clear();
        accepted = false;
        text(WR_PIN, L"");
        text(WR_MESSAGE, L"Aucune session en cours. Chaque demande nécessite votre autorisation.");
    }

    void render() {
        const bool idle = !worker.joinable() && !closing;
        const bool pending = online && !request.empty() && !accepted && !confirming;
        for (auto id : {WR_CODE_LABEL, WR_CODE, WR_ENROLL}) visible(id, !registered);
        visible(WR_ORG, registered);
        visible(WR_ONLINE, registered);
        enable(WR_SERVER, !registered && idle);
        enable(WR_CODE, idle);
        enable(WR_ENROLL, idle);
        enable(WR_ONLINE, idle);
        visible(WR_QUIT, online);
        text(IDCANCEL, online ? L"Masquer" : L"Fermer");
        text(WR_HINT, online ? L"Masquer garde le poste disponible. Une demande affichée sera refusée ou son accord retiré." : L"");
        InvalidateRect(GetDlgItem(window, WR_ONLINE), nullptr, TRUE);
        text(WR_ONLINE, online ? L"Arrêter la disponibilité" : L"Me rendre disponible");
        for (auto id : {WR_AUDIO, WR_CLIPBOARD}) {
            visible(id, control && !request.empty());
            enable(id, pending && idle);
        }
        visible(WR_PIN, pending && !control);
        visible(WR_PIN_LABEL, (pending && !control) || confirming);
        text(WR_PIN_LABEL, confirming ? L"Code unique" : L"Code de session");
        visible(WR_PASSCODE, confirming && !passcode.empty());
        visible(WR_ALLOW, pending);
        visible(WR_DECLINE, pending || accepted || confirming);
        text(WR_DECLINE, accepted ? L"Retirer" : confirming ? L"Annuler" : L"Refuser");
        enable(WR_ALLOW, idle && pending && (control || GetWindowTextLengthW(GetDlgItem(window, WR_PIN)) == 6));
        enable(WR_DECLINE, idle || (accepted && control));
        text(WR_ALLOW, control ? L"Partager" : L"Autoriser");
    }

    void start(Action next) {
        if (worker.joinable()) return;
        KillTimer(window, heartbeat);
        if (next == Action::Stop || next == Action::Decline) {
            stop = true;
            clearPasscode();
        }
        action = next;
        auto pin = field(window, WR_PIN);
        if (next == Action::Share) {
            const auto token = generateDirectToken();
            if (token.empty()) {
                text(WR_STATUS, L"Impossible de créer le code. Réessayez.");
                SetTimer(window, heartbeat, 5000, nullptr);
                return;
            }
            granted.audio = IsDlgButtonChecked(window, WR_AUDIO) == BST_CHECKED;
            granted.clipboard = IsDlgButtonChecked(window, WR_CLIPBOARD) == BST_CHECKED;
            passcode.assign(token.begin(), token.end());
            pin = passcode;
        }
        auto address = field(window, WR_SERVER);
        auto code = field(window, WR_CODE);
        if (action == Action::Enroll) {
            if (address.empty() || address.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.:") != address.npos) {
                text(WR_STATUS, L"Indiquez le serveur sans https://, par exemple annuaire.weaccess.pro.");
                return;
            }
            if (code.size() != 64 || code.find_first_not_of(L"0123456789abcdef") != code.npos) {
                text(WR_STATUS, L"Collez le code à 64 caractères depuis « Ajouter un poste ».");
                return;
            }
            text(WR_CODE, L"");
            text(WR_STATUS, L"Inscription en cours…");
        } else if (action == Action::Stop) {
            text(WR_STATUS, L"Arrêt en cours…");
        }
        // Only the UI thread accesses controls. It joins the worker before
        // consuming the result or releasing this window's state.
        worker = std::thread([this, address, code, pin, id = request, next] {
            result = next == Action::Enroll
                ? enroll(std::string(address.begin(), address.end()), std::string(code.begin(), code.end()))
                : respond(next, id, pin);
            PostMessageW(window, completed, 0, 0);
        });
        render();
    }

    void close() {
        stop = true;
        closing = true;
        KillTimer(window, heartbeat);
        if (worker.joinable()) { text(WR_STATUS, L"Fermeture en cours…"); return; }
        if (online) start(Action::Stop);
        else EndDialog(window, 0);
    }

    void finish() {
        if (!worker.joinable()) return;
        worker.join();
        const auto status = result.status;
        if (action == Action::Enroll) {
            registered = status == 201;
            text(WR_STATUS, registered ? L"Poste inscrit. Vous pouvez vous rendre disponible." :
                status == 403 ? L"Code expiré, refusé ou déjà utilisé. Demandez un nouveau code." :
                status == 409 ? L"Identité existante ou création de clé impossible." :
                status == 400 ? L"Vérifiez le serveur, le nom du poste et le code." :
                L"Échec de l’inscription. Vérifiez le réseau et le certificat HTTPS.");
        } else if (action == Action::Stop) {
            online = false;
            resetRequest();
            text(WR_STATUS, status == 204 ? L"Disponibilité arrêtée." : L"Arrêt local. La disponibilité expirera sur le serveur.");
        } else if (status == 401 || status == 403 || status == 404) {
            online = false;
            resetRequest();
            text(WR_STATUS, status == 404 ? L"Mettez à jour le contrôleur WeRemote." : L"Identité refusée, expirée ou révoquée.");
        } else if (status == 204 && !result.organization.empty()) {
            online = true;
            text(WR_ORG, (L"Organisation : " + result.organization).c_str());
            text(WR_STATUS, L"En ligne · disponible pour les demandes.");
            if (request != result.request) {
                resetRequest();
                if (!result.request.empty() && !closing) { restore(); FlashWindow(window, TRUE); }
            }
            // Approval is useful only to the same visible dialog that
            // generated this request's code. A restart cannot resume sharing.
            bool localGrant = confirming && !passcode.empty() && control && result.control &&
                request == result.request && !closing && !dismissAfter && IsWindowVisible(window) &&
                !IsIconic(window) && GetTickCount64() < codeDeadline;
            request = result.request;
            control = result.control;
            accepted = !request.empty() && result.state == L"approved";
            if (control && result.state == L"confirming") {
                if (action == Action::Share && !passcode.empty() && !closing && !dismissAfter) {
                    confirming = true;
                    codeDeadline = GetTickCount64() + 60000;
                    text(WR_PASSCODE, (passcode.substr(0, 3) + L"-" + passcode.substr(3)).c_str());
                }
                if (!confirming || GetTickCount64() >= codeDeadline) {
                    start(Action::Decline);
                    return;
                }
                text(WR_MESSAGE, L"Dictez ce code à l’administrateur de confiance. Il a 60 s pour le saisir. Le partage commencera après vérification.");
            } else if (accepted) {
                clearPasscode();
                text(WR_PIN, L"");
                if (control) {
                    if (localGrant && !sharing.joinable()) beginControl();
                    text(WR_MESSAGE, stop ? L"Partage terminé ou interrompu. Retirez l’accord avant de réessayer." :
                        L"PARTAGE AUTORISÉ · Écran, clavier et souris pendant 60 s au maximum. Cliquez sur Retirer pour arrêter.");
                } else text(WR_MESSAGE, L"Accord temporaire donné. Aucun écran partagé. Cliquez sur Retirer pour mettre fin au test.");
            } else if (!request.empty()) {
                text(WR_MESSAGE, control ?
                    L"Autoriser l’accès à tous les écrans, au clavier et à la souris pendant 60 s ? Cochez les options souhaitées avant de partager." :
                    L"Demande de test de votre administrateur. Confirmez son identité et demandez-lui le code à six chiffres. Aucun partage d’écran.");
            } else {
                resetRequest();
            }
        } else {
            resetRequest();
            text(WR_STATUS, status == 409 ? L"Demande terminée ou code incorrect." : L"Échange impossible. Vérifiez la connexion HTTPS.");
        }
        if (closing) { close(); return; }
        if (dismissAfter) { dismissAfter = false; if (online) { render(); SetTimer(window, heartbeat, 5000, nullptr); dismiss(); return; } }
        tray(online);
        if (!online || (status != 204 && !IsWindowVisible(window))) restore();
        render();
        if (registered && action == Action::Enroll) SetFocus(GetDlgItem(window, WR_ONLINE));
        if (online) SetTimer(window, heartbeat, confirming ? 1000 : 5000, nullptr);
    }
};

INT_PTR CALLBACK dialogProc(HWND window, UINT msg, WPARAM w, LPARAM l) {
    auto* p = reinterpret_cast<Dialog*>(GetWindowLongPtrW(window, DWLP_USER));
    if (msg == WM_INITDIALOG) {
        p = reinterpret_cast<Dialog*>(l);
        SetWindowLongPtrW(window, DWLP_USER, l);
        p->window = window;
        p->icon.cbSize = sizeof(p->icon);
        p->icon.hWnd = window;
        p->icon.uID = 1;
        p->icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        p->icon.uCallbackMessage = trayMessage;
        p->icon.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101));
        wcscpy_s(p->icon.szTip, L"WeRemote · Disponibilité activée");
        SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(p->icon.hIcon));
        p->colors();
        LOGFONTW font{};
        GetObjectW(reinterpret_cast<HFONT>(SendMessageW(window, WM_GETFONT, 0, 0)), sizeof font, &font);
        font.lfWeight = FW_SEMIBOLD;
        p->heading = CreateFontIndirectW(&font);
        for (int id : {WR_TITLE, WR_SECTION, WR_PASSCODE})
            SendDlgItemMessageW(window, id, WM_SETFONT, reinterpret_cast<WPARAM>(p->heading), TRUE);
        auto server = controller();
        p->registered = !server.empty();
        p->text(WR_SERVER, p->registered ? server.c_str() : L"annuaire.weaccess.pro");
        p->text(WR_STATUS, p->registered ? L"Poste déjà inscrit sur ce profil Windows." : L"Vérifiez le serveur avant de saisir votre code.");
        SendDlgItemMessageW(window, WR_SERVER, EM_SETLIMITTEXT, 260, 0);
        SendDlgItemMessageW(window, WR_CODE, EM_SETLIMITTEXT, 96, 0);
        SendDlgItemMessageW(window, WR_PIN, EM_SETLIMITTEXT, 6, 0);
        p->render();
        SetFocus(GetDlgItem(window, p->registered ? WR_ONLINE : WR_SERVER));
        return FALSE;
    }
    if (!p) return FALSE;
    if (p->taskbar && msg == p->taskbar && p->inTray) {
        p->inTray = false;
        p->tray(true);
        if (!p->inTray) p->restore();
        return TRUE;
    }
    switch (msg) {
    case WM_DESTROY:
        p->tray(false);
        if (p->heading) DeleteObject(p->heading);
        return TRUE;
    case WM_SETTINGCHANGE: case WM_THEMECHANGED: p->colors(); return TRUE;
    case WM_CTLCOLORDLG: return reinterpret_cast<INT_PTR>(panel_ui::theme.surfaceBrush);
    case WM_CTLCOLORBTN: case WM_CTLCOLOREDIT: case WM_CTLCOLORSTATIC: {
        const auto& t = panel_ui::theme;
        auto dc = reinterpret_cast<HDC>(w);
        int id = GetDlgCtrlID(reinterpret_cast<HWND>(l));
        bool edit = msg == WM_CTLCOLOREDIT;
        SetTextColor(dc, id == WR_HINT ? t.muted : id == WR_STATUS && p->online ? t.goodText : t.ink);
        SetBkColor(dc, edit ? t.card : t.bg);
        SetDCBrushColor(dc, t.card);
        if (edit) return reinterpret_cast<INT_PTR>(GetStockObject(DC_BRUSH));
        return reinterpret_cast<INT_PTR>(t.surfaceBrush);
    }
    case WM_DRAWITEM:
        p->button(*reinterpret_cast<DRAWITEMSTRUCT*>(l));
        return TRUE;
    case trayMessage:
        if (l == WM_LBUTTONUP) p->restore();
        if (l == WM_RBUTTONUP) p->menu();
        return TRUE;
    case reopen: p->restore(); return TRUE;
    case WM_TIMER:
        if (w == heartbeat && p->online && !p->closing) p->start(Action::Available);
        return TRUE;
    case WM_SYSCOMMAND:
        if ((w & 0xfff0) == SC_MINIMIZE && p->control && !p->request.empty()) {
            p->dismiss();
            return TRUE;
        }
        return FALSE;
    case WM_CLOSE: p->dismiss(); return TRUE;
    case completed: p->finish(); return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == WR_DECLINE && p->accepted && p->control && p->worker.joinable()) {
            p->stop = true;
            p->dismissAfter = true;
            return TRUE;
        }
        if (LOWORD(w) == WR_QUIT) { p->close(); return TRUE; }
        if (LOWORD(w) == IDCANCEL) { p->dismiss(); return TRUE; }
        if (LOWORD(w) == WR_PIN && HIWORD(w) == EN_CHANGE) {
            p->enable(WR_ALLOW, !p->worker.joinable() && GetWindowTextLengthW(GetDlgItem(window, WR_PIN)) == 6);
            return TRUE;
        }
        if (HIWORD(w) != BN_CLICKED || p->closing || p->worker.joinable()) return FALSE;
        switch (LOWORD(w)) {
        case WR_VIDEO: {
            wchar_t exe[32768]{};
            DWORD length = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
            if (!length || length >= ARRAYSIZE(exe) ||
                reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"open", exe, L"--weremote-video-test", nullptr, SW_SHOWNORMAL)) <= 32)
                p->text(WR_STATUS, L"Impossible de lancer le test vidéo.");
            return TRUE;
        }
        case WR_ENROLL: if (!p->registered) p->start(Action::Enroll); return TRUE;
        case WR_ONLINE: if (p->registered) p->start(p->online ? Action::Stop : Action::Available); return TRUE;
        case WR_ALLOW:
            if (!p->request.empty() && !p->accepted && !p->confirming)
                p->start(p->control ? Action::Share : Action::Approve);
            return TRUE;
        case WR_DECLINE: if (!p->request.empty()) p->start(Action::Decline); return TRUE;
        }
    }
    return FALSE;
}
} // namespace

int showDialog(HWND owner) {
    HANDLE single = CreateMutexW(nullptr, FALSE, L"Local\\TailRemote.WeRemote.Dialog");
    if (!single) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        auto existing = FindWindowW(L"#32770", L"WeRemote — TailRemote");
        if (existing) PostMessageW(existing, reopen, 0, 0);
        CloseHandle(single);
        return existing ? 0 : 1;
    }
    Dialog state;
    auto rc = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(WR_DIALOG), owner,
                              dialogProc, reinterpret_cast<LPARAM>(&state));
    state.endControl();
    if (state.worker.joinable()) state.worker.join();
    CloseHandle(single);
    return rc == -1 ? 1 : 0;
}
} // namespace tv::weremote
