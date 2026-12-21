#include "WeRemoteDialog.h"
#include "WeRemoteIds.h"
#include "weremote/Enrollment.h"
#include <thread>

namespace tv::weremote {
namespace {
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
    std::thread worker;
    Action action{};
    Result result;

    void text(int id, const wchar_t* value) { SetDlgItemTextW(window, id, value); }
    void visible(int id, bool show) { ShowWindow(GetDlgItem(window, id), show ? SW_SHOW : SW_HIDE); }
    void enable(int id, bool on) { EnableWindow(GetDlgItem(window, id), on); }

    void resetRequest() {
        request.clear();
        accepted = false;
        text(WR_PIN, L"");
        text(WR_MESSAGE, L"Test de consentement uniquement. Aucun écran ni contrôle à distance.");
    }

    void render() {
        const bool idle = !worker.joinable() && !closing;
        const bool pending = online && !request.empty() && !accepted;
        for (auto id : {WR_CODE_LABEL, WR_CODE, WR_ENROLL}) visible(id, !registered);
        visible(WR_ORG, registered);
        visible(WR_ONLINE, registered);
        enable(WR_SERVER, !registered && idle);
        enable(WR_CODE, idle);
        enable(WR_ENROLL, idle);
        enable(WR_ONLINE, idle);
        text(WR_ONLINE, online ? L"Arrêter la disponibilité" : L"Me rendre disponible");
        for (auto id : {WR_PIN_LABEL, WR_PIN, WR_ALLOW}) visible(id, pending);
        visible(WR_DECLINE, pending || accepted);
        text(WR_DECLINE, accepted ? L"Retirer" : L"Refuser");
        enable(WR_ALLOW, idle && pending && GetWindowTextLengthW(GetDlgItem(window, WR_PIN)) == 6);
        enable(WR_DECLINE, idle);
    }

    void start(Action next) {
        if (worker.joinable()) return;
        KillTimer(window, heartbeat);
        action = next;
        auto pin = field(window, WR_PIN);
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
            text(WR_STATUS, L"En ligne · disponible pour les demandes de test.");
            if (request != result.request) {
                resetRequest();
                if (!result.request.empty()) FlashWindow(window, TRUE);
            }
            request = result.request;
            accepted = !request.empty() && result.state == L"approved";
            if (accepted) {
                text(WR_PIN, L"");
                text(WR_MESSAGE, L"Accord temporaire donné. Aucun écran partagé. Cliquez sur Retirer pour mettre fin au test.");
            } else if (!request.empty()) {
                text(WR_MESSAGE, L"Demande de test de votre administrateur. Confirmez son identité et demandez-lui le code à six chiffres. Aucun partage d’écran.");
            } else {
                resetRequest();
            }
        } else {
            resetRequest();
            text(WR_STATUS, status == 409 ? L"Demande terminée ou code incorrect." : L"Échange impossible. Vérifiez la connexion HTTPS.");
        }
        if (closing) { close(); return; }
        render();
        if (registered && action == Action::Enroll) SetFocus(GetDlgItem(window, WR_ONLINE));
        if (online) SetTimer(window, heartbeat, 5000, nullptr);
    }
};

INT_PTR CALLBACK dialogProc(HWND window, UINT msg, WPARAM w, LPARAM l) {
    auto* p = reinterpret_cast<Dialog*>(GetWindowLongPtrW(window, DWLP_USER));
    if (msg == WM_INITDIALOG) {
        p = reinterpret_cast<Dialog*>(l);
        SetWindowLongPtrW(window, DWLP_USER, l);
        p->window = window;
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
    switch (msg) {
    case WM_TIMER:
        if (w == heartbeat && p->online && !p->closing) p->start(Action::Available);
        return TRUE;
    case WM_CLOSE: p->close(); return TRUE;
    case completed: p->finish(); return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == IDCANCEL) { p->close(); return TRUE; }
        if (LOWORD(w) == WR_PIN && HIWORD(w) == EN_CHANGE) {
            p->enable(WR_ALLOW, !p->worker.joinable() && GetWindowTextLengthW(GetDlgItem(window, WR_PIN)) == 6);
            return TRUE;
        }
        if (HIWORD(w) != BN_CLICKED || p->closing || p->worker.joinable()) return FALSE;
        switch (LOWORD(w)) {
        case WR_ENROLL: if (!p->registered) p->start(Action::Enroll); return TRUE;
        case WR_ONLINE: if (p->registered) p->start(p->online ? Action::Stop : Action::Available); return TRUE;
        case WR_ALLOW: if (!p->request.empty() && !p->accepted) p->start(Action::Approve); return TRUE;
        case WR_DECLINE: if (!p->request.empty()) p->start(Action::Decline); return TRUE;
        }
    }
    return FALSE;
}
} // namespace

int showDialog(HWND owner) {
    Dialog state;
    auto rc = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(WR_DIALOG), owner,
                              dialogProc, reinterpret_cast<LPARAM>(&state));
    if (state.worker.joinable()) state.worker.join();
    return rc == -1 ? 1 : 0;
}
} // namespace tv::weremote
