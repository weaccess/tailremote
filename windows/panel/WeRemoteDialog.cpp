#include "PanelInternal.h"
#include "WeRemoteDialog.h"
#include "WeRemoteIds.h"
#include "weremote/Invitation.h"
#include "weremote/Enrollment.h"
#include "weremote/Control.h"
#include "DirectNetwork.h"
#include <thread>

namespace tv::weremote {
namespace {
constexpr UINT trayMessage = WM_APP + 74;
constexpr UINT completed = WM_APP + 73;
constexpr UINT_PTR heartbeat = 1;
constexpr UINT idlePollMs = 1000;

std::wstring field(HWND window, int id) {
    wchar_t buffer[Invitation::maxSize+2]{};
    const int size = GetDlgItemTextW(window, id, buffer, ARRAYSIZE(buffer));
    std::wstring value(buffer, size);
    SecureZeroMemory(buffer, sizeof(buffer));
    value.erase(0, value.find_first_not_of(L" \r\n\t"));
    if (!value.empty()) value.erase(value.find_last_not_of(L" \r\n\t") + 1);
    return value;
}

struct Dialog {
    HWND window{}, owner{};
    bool connected{}, password{}, automatic{};
    void wipeFields() {
        text(WR_PASSWORD, L"");
        text(WR_REPEAT, L"");
    }
    bool registered{}, online{}, closing{}, accepted{}, stopAfterPoll{}, saveFailed{};
    std::wstring request, organization;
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

    void indicate(bool active) {
        SetWindowTextW(owner, active ? L"WeRemote · Partage en cours" : L"WeRemote");
        wcscpy_s(icon.szTip, active ? L"WeRemote · Partage en cours · Clic droit pour arrêter" :
                                      L"WeRemote · Disponibilité activée");
        if (inTray) Shell_NotifyIconW(NIM_MODIFY, &icon);
    }

    void endControl() {
        stop = true;
        if (sharing.joinable()) {
            SetWindowPos(owner, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            sharing.join();
            indicate(false);
        }
    }

    void beginControl() {
        restore();
        SetWindowPos(owner, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        stop = false;
        indicate(true);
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
        SendMessageW(owner, openTab, 0, 0);
        ShowWindow(owner, SW_RESTORE);
        SetForegroundWindow(owner);
    }

    void tray(bool add) {
        if (inTray == add) return;
        inTray = Shell_NotifyIconW(add ? NIM_ADD : NIM_DELETE, &icon) && add;
    }

    void dismiss() {
        // Closing the window is not a withdrawal. The tray retains a visible
        // sharing indicator and the local Stop command while the panel is hidden.
        if (accepted && control && !stop && !closing) {
            tray(true);
            ShowWindow(owner, inTray ? SW_HIDE : SW_SHOWMINNOACTIVE);
            return;
        }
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
        ShowWindow(owner, inTray ? SW_HIDE : SW_SHOWMINNOACTIVE);
    }

    void menu() {
        HMENU popup = CreatePopupMenu();
        if (!popup) return;
        AppendMenuW(popup, MF_STRING, 1, L"Ouvrir WeRemote");
        if (accepted && control) AppendMenuW(popup, MF_STRING, 3, L"Arrêter le partage");
        AppendMenuW(popup, MF_STRING, 2, L"Arrêter et quitter WeRemote");
        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(owner);
        auto cmd = TrackPopupMenu(popup, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, owner, nullptr);
        DestroyMenu(popup);
        if (cmd == 1) restore();
        if (cmd == 2) close();
        if (cmd == 3 && accepted && control) SendMessageW(window, WM_COMMAND, WR_DECLINE, 0);
    }

    void colors() {
        panel_ui::initThemeColors();
        BOOL dark = panel_ui::theme.darkMode;
        DwmSetWindowAttribute(owner, 20, &dark, sizeof dark);
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }

    void button(const DRAWITEMSTRUCT& b) {
        const auto& t = panel_ui::theme;
        bool primary = b.CtlID == WR_ALLOW || b.CtlID == WR_ENROLL ||
                       b.CtlID == WR_SAVE;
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
        automatic = false;
        for (auto id : {WR_AUDIO, WR_CLIPBOARD}) CheckDlgButton(window, id, BST_UNCHECKED);
        control = false;
        request.clear();
        text(WR_OPERATOR, L"");
        accepted = false;
        text(WR_PIN, L"");
        text(WR_MESSAGE, L"");
    }

    void resetProfile() {
        if (online || closing || !request.empty() || worker.joinable() || sharing.joinable()) return;
        if (profileUsesLock()) {
            MessageBoxW(owner, L"Décochez d’abord le déverrouillage à distance dans la version installée de WeRemote.",
                        L"WeRemote", MB_OK | MB_ICONINFORMATION);
            return;
        }
        if (MessageBoxW(owner,
                L"Supprimer l’inscription de ce profil Windows, sa clé locale et son autorisation de mot de passe ?\n\n"
                L"Révoquez aussi l’ancienne fiche dans la console. Vous devrez utiliser une nouvelle invitation.",
                L"WeRemote · Réinitialiser", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
        if (online || closing || worker.joinable() || !IsWindow(window)) return;
        if (!forgetProfile()) {
            text(WR_STATUS, L"Réinitialisation impossible. Vérifiez le déverrouillage et les droits du profil.");
            return;
        }
        KillTimer(window, heartbeat);
        resetRequest();
        result = {};
        registered = connected = password = saveFailed = false;
        wipeFields();
        text(WR_SERVER, L"");
        text(WR_CODE, L"");
        text(WR_STATUS, L"Inscription locale supprimée. Saisissez une nouvelle invitation.");
        render();
        SetFocus(GetDlgItem(window, WR_CODE));
    }

    bool canSetSharing() const {
        return registered && password && online && connected && request.empty() && !sharing.joinable() &&
               !closing && !stopAfterPoll && (!worker.joinable() || action == Action::Available);
    }

    void showSharing() {
        const auto saved = passwordSharing();
        CheckDlgButton(window, WR_PASSWORD_AUDIO, saved.audio ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, WR_PASSWORD_CLIPBOARD, saved.clipboard ? BST_CHECKED : BST_UNCHECKED);
    }

    void render() {
        const bool idle = !worker.joinable() && !closing;
        const bool pending = online && !request.empty() && !accepted && !confirming;
        const bool configure = registered && !online;
        const bool waiting = online && request.empty();
        for (auto id : {WR_TITLE, WR_SERVER, WR_CODE_LABEL, WR_CODE, WR_ENROLL}) visible(id, !registered);
        visible(WR_ORG, registered);
        visible(WR_STATUS, request.empty());
        visible(WR_OPERATOR, !request.empty());
        visible(WR_RESET, configure);
        visible(WR_REPAIR, !registered && result.status == 409);
        enable(WR_RESET, configure && idle);
        enable(WR_REPAIR, !registered && idle);
        RECT pos{0, registered ? 17L : 68L, 286, registered ? 38L : 99L};
        MapDialogRect(window, &pos);
        RECT bounds{};
        GetClientRect(window, &bounds);
        MoveWindow(GetDlgItem(window, WR_STATUS), 0, pos.top, bounds.right, pos.bottom-pos.top, TRUE);
        enable(WR_CODE, idle);
        enable(WR_ENROLL, idle && !registered && GetWindowTextLengthW(GetDlgItem(window, WR_CODE)) > 0);
        visible(WR_QUIT, waiting);
        visible(WR_HINT, waiting);
        if (waiting && password) showSharing();
        for (auto id : {WR_PASSWORD_AUDIO, WR_PASSWORD_CLIPBOARD}) {
            visible(id, waiting && password);
            enable(id, canSetSharing());
        }
        visible(WR_MESSAGE, registered);
        for (auto id : {WR_LABEL, WR_PASSWORD, WR_AGAIN, WR_REPEAT, WR_SAVE, WR_REMOVE}) {
            visible(id, configure && (id != WR_REMOVE || password));
            enable(id, configure && idle);
        }
        if (configure) {
            text(WR_ORG, (L"Annuaire · " + field(window, WR_SERVER)).c_str());
            text(WR_MESSAGE, password ?
                L"Mot de passe enregistré. Activez la disponibilité pour choisir le partage du son et du presse-papiers." :
                L"Facultatif · Autoriser la prise en main sans confirmation locale. Utilisez 14 à 64 caractères ASCII, chiffres et lettres.");
            text(WR_SAVE, password ? L"Remplacer" : L"Autoriser l’accès");
        } else if (waiting) {
            text(WR_HINT, saveFailed ? L"État non sauvegardé. Vérifiez les droits du profil Windows." :
                L"Fermer garde la connexion. Le choix reste mémorisé.");
            text(WR_MESSAGE, password ?
                L"Mot de passe actif. Les options cochées seront autorisées pour chaque accès par mot de passe au bureau déverrouillé." :
                L"Chaque prise en main nécessite votre accord et un code unique.");
        }
        panel_ui::render(true);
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

    void start(Action next, std::wstring secret = {}) {
        if (worker.joinable()) return;
        KillTimer(window, heartbeat);
        if (next == Action::Stop || next == Action::Decline) {
            stop = true;
            clearPasscode();
        }
        action = next;
        auto pin = next == Action::Password ? std::move(secret) : field(window, WR_PIN);
        wipeFields();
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
        Invitation invitation;
        if (action == Action::Enroll) {
            // The read-only display is never used as enrollment input.
            auto value = field(window, WR_CODE);
            const bool valid = invitation.parse(value);
            if (!value.empty()) SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
            if (!valid) {
                text(WR_SERVER, L"");
                text(WR_STATUS, L"Collez le code d’invitation complet depuis « Ajouter un poste ».");
                return;
            }
            const auto& address = invitation.server;
            const auto prompt = L"Inscrire ce poste sur https://" + address +
                L" ?\n\nVérifiez cette adresse auprès de votre administrateur. Ce serveur pourra demander une prise en main.";
            if (MessageBoxW(owner, prompt.c_str(), L"WeRemote · Vérifier le serveur",
                            MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES ||
                closing || registered || worker.joinable() || !IsWindow(window)) return;
            text(WR_CODE, L"");
            text(WR_SERVER, address.c_str());
            text(WR_STATUS, L"Inscription en cours…");
        } else if (action == Action::Stop) {
            text(WR_STATUS, L"Arrêt en cours…");
        }
        // Only the UI thread accesses controls. It joins the worker before
        // consuming the result or releasing this window's state.
        worker = std::thread([this, invitation = std::move(invitation), pin = std::move(pin), id = request, next]() mutable {
            result = next == Action::Enroll
                ? enroll(std::string(invitation.server.begin(), invitation.server.end()),
                         std::string(invitation.code.begin(), invitation.code.end()))
                : respond(next, id, pin);
            if (!invitation.code.empty())
                SecureZeroMemory(invitation.code.data(), invitation.code.size() * sizeof(wchar_t));
            SecureZeroMemory(pin.data(), pin.size() * sizeof(wchar_t));
            PostMessageW(window, completed, 0, 0);
        });
        // A background renewal leaves the idle panel usable. There is no
        // visible transition until the directory reports a change.
        if (next != Action::Available || !connected || !request.empty()) render();
    }

    void connectDirectory() {
        // The switch reflects the user's choice. Only a successful reply
        // marks the panel ready, including when Windows starts before Wi-Fi.
        online = true;
        connected = false;
        text(WR_STATUS, L"Connexion à l’annuaire…");
        start(Action::Available);
    }

    void close() {
        stop = true;
        closing = true;
        KillTimer(window, heartbeat);
        if (worker.joinable()) { text(WR_STATUS, L"Fermeture en cours…"); return; }
        if (online) start(Action::Stop);
        else DestroyWindow(owner);
    }

    void finish() {
        if (!worker.joinable()) return;
        worker.join();
        if (stopAfterPoll) {
            // A local stop takes precedence even if this reply brought an
            // approved request. Never apply the stale reply or restart polling.
            stopAfterPoll = false;
            start(Action::Stop);
            return;
        }
        const auto status = result.status;
        if (action == Action::Available && online && connected && !closing && !dismissAfter &&
            request.empty() && result.request.empty() && status == 204 && result.organization == organization) {
            tray(true);
            SetTimer(window, heartbeat, idlePollMs, nullptr);
            return;
        }
        if (action == Action::Password) {
            password = hasPassword();
            text(WR_STATUS, status != 204 ? L"Modification non confirmée. Vérifiez le contrôleur et réessayez." :
                password ? L"Mot de passe enregistré. Activez la disponibilité pour recevoir les demandes." :
                           L"Autorisation supprimée. Le code unique reste disponible.");
        } else if (action == Action::Enroll) {
            registered = status == 201;
            if (!registered) text(WR_SERVER, L"");
            text(WR_STATUS, registered ? L"Poste inscrit. Vous pouvez vous rendre disponible." :
                status == 403 ? L"Code expiré, refusé ou déjà utilisé. Demandez un nouveau code." :
                status == 409 ? L"Identité existante ou création de clé impossible." :
                status == 400 ? L"Vérifiez le serveur, le nom du poste et le code." :
                L"Échec de l’inscription. Vérifiez le réseau et le certificat HTTPS.");
        } else if (action == Action::Stop) {
            connected = online = false;
            resetRequest();
            text(WR_STATUS, saveFailed ? L"Arrêt local non mémorisé. Vérifiez les droits du profil Windows avant de rouvrir WeRemote." :
                status == 204 ? L"Disponibilité arrêtée." : L"Arrêt local. La disponibilité expirera sur le serveur.");
        } else if (status == 401 || status == 403 || status == 404) {
            if (action == Action::Available) rememberAvailability(false);
            connected = online = false;
            resetRequest();
            text(WR_STATUS, status == 404 ? L"Mettez à jour le contrôleur WeRemote." : L"Identité refusée ou révoquée. Réinitialisez avant de réinscrire ce poste.");
        } else if (status == 204 && !result.organization.empty()) {
            connected = online = true;
            organization = result.organization;
            text(WR_ORG, (L"Organisation : " + organization).c_str());
            text(WR_STATUS, L"En ligne · disponible pour les demandes.");
            const bool fresh = request != result.request;
            if (fresh) {
                resetRequest();
                if (!result.request.empty() && !closing) {
                    // The controller binds the account to this request. Keep
                    // the identity visible through code exchange and sharing.
                    text(WR_OPERATOR, result.operatorEmail.empty() ?
                        L"Identité indisponible · Vérifiez le contrôleur" :
                        (L"Technicien : " + result.operatorEmail).c_str());
                    restore();
                    FlashWindow(owner, TRUE);
                }
            }
            // A password grant is valid only on a fresh request while the
            // enrolled user has already enabled availability in this process.
            automatic = fresh ? action == Action::Available && password &&
                result.control && result.state == L"approved" && !result.grant.empty() : automatic;
            bool localGrant = !closing && !dismissAfter && IsWindowVisible(window) && !IsIconic(owner) &&
                ((automatic && fresh) || (confirming && !passcode.empty() && control && result.control &&
                !fresh && GetTickCount64() < codeDeadline));
            request = result.request;
            control = result.control;
            accepted = !request.empty() && result.state == L"approved";
            if (automatic && fresh) {
                // Capture local choices once, only after validation of this grant.
                // The disabled session checkboxes never edit the saved settings.
                granted = passwordSharing(result.grant);
                CheckDlgButton(window, WR_AUDIO, granted.audio ? BST_CHECKED : BST_UNCHECKED);
                CheckDlgButton(window, WR_CLIPBOARD, granted.clipboard ? BST_CHECKED : BST_UNCHECKED);
            }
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
                        automatic ? L"PARTAGE ACTIF · Accès par mot de passe. Cliquez sur Retirer pour arrêter." :
                        L"PARTAGE AUTORISÉ · Écran, clavier et souris. Cliquez sur Retirer pour arrêter.");
                } else text(WR_MESSAGE, L"Accord temporaire donné. Aucun écran partagé. Cliquez sur Retirer pour mettre fin au test.");
            } else if (!request.empty()) {
                text(WR_MESSAGE, control ?
                    L"Autoriser l’accès à tous les écrans, au clavier et à la souris ? Cochez les options souhaitées avant de partager." :
                    L"Demande de test de votre administrateur. Confirmez son identité et demandez-lui le code à six chiffres. Aucun partage d’écran.");
            } else {
                resetRequest();
            }
        } else {
            connected = false;
            resetRequest();
            text(WR_STATUS, status == 409 ? L"Demande terminée ou code incorrect." :
                L"Annuaire inaccessible. Nouvelle tentative dans 5 secondes.");
        }
        if (closing) { close(); return; }
        if (dismissAfter) { dismissAfter = false; if (online) { render(); SetTimer(window, heartbeat, 5000, nullptr); dismiss(); return; } }
        tray(online);
        if (!online && !IsWindowVisible(owner)) restore();
        render();
        if (registered && action == Action::Enroll) SetFocus(owner);
        // Do not pay a five-second polling interval before the first frame.
        // Keep the slower renewal while sharing or on connection errors.
        if (online) SetTimer(window, heartbeat,
            !connected || accepted ? 5000 : confirming ? 250 : request.empty() ? idlePollMs : 2000, nullptr);
    }
};

INT_PTR CALLBACK dialogProc(HWND window, UINT msg, WPARAM w, LPARAM l) {
    auto* p = reinterpret_cast<Dialog*>(GetWindowLongPtrW(window, DWLP_USER));
    if (msg == WM_INITDIALOG) {
        p = reinterpret_cast<Dialog*>(l);
        SetWindowLongPtrW(window, DWLP_USER, l);
        p->window = window;
        p->owner = GetParent(window);
        // Keep the form aligned with the card at the current system DPI.
        RECT bounds{};
        GetClientRect(window, &bounds);
        const int formWidth = panel_ui::px(panel_ui::kDefaultW - 48);
        if (bounds.right > 0) {
            for (HWND item = GetWindow(window, GW_CHILD); item; item = GetWindow(item, GW_HWNDNEXT)) {
                RECT box{};
                GetWindowRect(item, &box);
                MapWindowPoints(nullptr, window, reinterpret_cast<POINT*>(&box), 2);
                MoveWindow(item, MulDiv(box.left, formWidth, bounds.right), box.top,
                           MulDiv(box.right-box.left, formWidth, bounds.right), box.bottom-box.top, FALSE);
            }
            SetWindowPos(window, nullptr, 0, 0, formWidth, bounds.bottom, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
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
        for (int id : {WR_TITLE, WR_ORG, WR_PASSCODE})
            SendDlgItemMessageW(window, id, WM_SETFONT, reinterpret_cast<WPARAM>(p->heading), TRUE);
        auto server = controller();
        p->registered = !server.empty();
        p->password = p->registered && hasPassword();
        for (int id : {WR_PASSWORD, WR_REPEAT}) SendDlgItemMessageW(window, id, EM_SETLIMITTEXT, 65, 0);
        p->text(WR_SERVER, server.c_str());
        p->text(WR_STATUS, p->registered ? L"Poste déjà inscrit sur ce profil Windows." : L"Collez le code d’inscription. Le serveur sera renseigné automatiquement.");
        SendDlgItemMessageW(window, WR_SERVER, EM_SETLIMITTEXT, 260, 0);
        SendDlgItemMessageW(window, WR_CODE, EM_SETLIMITTEXT, Invitation::maxSize+1, 0);
        SendDlgItemMessageW(window, WR_PIN, EM_SETLIMITTEXT, 6, 0);
        if (p->registered && resumeAvailability()) p->connectDirectory();
        else p->render();
        return FALSE;
    }
    if (!p) return FALSE;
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

    case WM_TIMER:
        if (w == heartbeat && p->online && !p->closing) p->start(Action::Available);
        return TRUE;
    case WM_CLOSE: p->dismiss(); return TRUE;
    case completed: p->finish(); return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == WR_DECLINE && p->accepted && p->control && p->worker.joinable()) {
            p->stop = true;
            p->dismissAfter = true;
            return TRUE;
        }
        if (LOWORD(w) == WR_QUIT) { p->close(); return TRUE; }
        if (LOWORD(w) == IDCANCEL) { PostMessageW(p->owner, WM_CLOSE, 0, 0); return TRUE; }
        if (LOWORD(w) == WR_CODE && HIWORD(w) == EN_CHANGE && !p->registered && !p->worker.joinable()) {
            auto value = field(window, WR_CODE);
            Invitation invitation;
            const bool valid = invitation.parse(value);
            p->text(WR_SERVER, invitation.server.c_str());
            p->enable(WR_ENROLL, valid && !p->closing);
            if (valid) {
                SecureZeroMemory(invitation.code.data(), invitation.code.size() * sizeof(wchar_t));
                p->text(WR_STATUS, L"Vérifiez le serveur avant de confirmer l’inscription.");
            } else p->text(WR_STATUS, value.empty() ? L"Collez le code d’invitation depuis « Ajouter un poste »."
                                                      : L"Invitation Windows incorrecte ou incomplète.");
            if (!value.empty()) SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
            return TRUE;
        }
        if (LOWORD(w) == WR_PIN && HIWORD(w) == EN_CHANGE) {
            p->enable(WR_ALLOW, !p->worker.joinable() && GetWindowTextLengthW(GetDlgItem(window, WR_PIN)) == 6);
            return TRUE;
        }
        // A background presence renewal must not lose a local click. Never
        // change permissions during an incoming request or an active session.
        if (HIWORD(w) == BN_CLICKED && (LOWORD(w) == WR_PASSWORD_AUDIO || LOWORD(w) == WR_PASSWORD_CLIPBOARD)) {
            if (p->canSetSharing() && !rememberPasswordSharing(
                    IsDlgButtonChecked(window, WR_PASSWORD_AUDIO) == BST_CHECKED,
                    IsDlgButtonChecked(window, WR_PASSWORD_CLIPBOARD) == BST_CHECKED)) {
                p->text(WR_HINT, L"Options non enregistrées. Vérifiez les droits du profil Windows.");
            }
            p->showSharing();
            return TRUE;
        }
        if (HIWORD(w) != BN_CLICKED || p->closing || p->worker.joinable()) return FALSE;
        switch (LOWORD(w)) {
        case WR_REPAIR:
        case WR_RESET: p->resetProfile(); return TRUE;
        case WR_SAVE: {
            if (!p->registered || p->online) return TRUE;
            auto secret = field(window, WR_PASSWORD), repeat = field(window, WR_REPEAT);
            bool valid = secret.size() >= 14 && secret.size() <= 64 && secret == repeat &&
                secret.find_first_of(L"0123456789") != secret.npos &&
                secret.find_first_of(L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") != secret.npos;
            for (auto ch : secret) if (ch < 33 || ch > 126) valid = false;
            SecureZeroMemory(repeat.data(), repeat.size() * sizeof(wchar_t));
            if (valid) p->start(Action::Password, std::move(secret));
            else {
                SecureZeroMemory(secret.data(), secret.size() * sizeof(wchar_t));
                p->text(WR_STATUS, L"Deux saisies identiques, 14 à 64 caractères sans espace, dont une lettre et un chiffre.");
            }
            return TRUE;
        }
        case WR_REMOVE: if (p->registered && !p->online && p->password) p->start(Action::Password); return TRUE;
        case WR_ENROLL: if (!p->registered) p->start(Action::Enroll); return TRUE;
        case WR_ALLOW:
            if (!p->request.empty() && !p->accepted && !p->confirming)
                p->start(p->control ? Action::Share : Action::Approve);
            return TRUE;
        case WR_DECLINE: if (!p->request.empty()) p->start(Action::Decline); return TRUE;
        }
    }
    return FALSE;
}
Dialog page;
} // namespace

void mount(HWND owner) {
    CreateDialogParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(WR_DIALOG), owner,
                       dialogProc, reinterpret_cast<LPARAM>(&page));
}

void place(bool visible, int width) {
    if (!page.window) return;
    if (!visible) {
        if (IsWindowVisible(page.window)) page.wipeFields();
        ShowWindow(page.window, SW_HIDE);
        return;
    }
    RECT rect{};
    GetWindowRect(page.window, &rect);
    const int left = (panel_ui::px(width) - (rect.right - rect.left)) / 2;
    SetWindowPos(page.window, HWND_TOP, left, panel_ui::px(164), 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

bool restoreTray(UINT message) {
    if (!page.taskbar || message != page.taskbar || !page.inTray || !page.window) return false;
    page.inTray = false;
    page.tray(true);
    if (!page.inTray) page.restore();
    return true;
}
bool enabled() { return page.online; }
bool ready() { return page.online && page.connected; }
bool locked() { return !page.request.empty(); }
bool sharing() { return page.accepted && page.control && !page.stop; }
bool canToggle() {
    return page.window && page.registered && !page.closing && !page.stopAfterPoll &&
           (!page.worker.joinable() || (page.online && page.action == Action::Available));
}
void toggle() {
    if (!canToggle()) return;
    // Remember the switch, independently of closing or quitting the app.
    page.saveFailed = !rememberAvailability(!page.online);
    if (!page.online) {
        page.connectDirectory();
        return;
    }
    if (page.worker.joinable()) {
        // Stop local control immediately, then serialize the withdrawal
        // behind the in-flight renewal so it cannot put us back online.
        page.stopAfterPoll = true;
        page.stop = true;
        page.clearPasscode();
        page.text(WR_STATUS, L"Arrêt en cours…");
        page.render();
        return;
    }
    page.start(Action::Stop);
}
bool dismissPanel() {
    if (!page.window || (!page.online && !page.worker.joinable())) return false;
    page.wipeFields();
    page.dismiss();
    return true;
}
bool handleKey(MSG& msg) {
    return page.window && msg.message == WM_KEYDOWN && msg.wParam == VK_TAB &&
        IsChild(page.window, msg.hwnd) && IsDialogMessageW(page.window, &msg);
}
void unmount() {
    if (!page.window) return;
    page.endControl();
    if (page.worker.joinable()) page.worker.join();
    DestroyWindow(page.window);
    page.window = nullptr;
}
} // namespace tv::weremote
