#pragma once

// This modal is intentionally separate from the enrolled panel. Closing it
// withdraws the offer, including while a network operation is in flight.
struct GuestDialog {
    HWND window{};
    std::string address;
    Result offer{}, response{};
    std::thread worker;
    std::atomic_bool stop{false};
    bool closing{}, sharing{}, pending{}, anonymous{};
    HFONT font{};

    void text(int id, const std::wstring& value) {
        SetDlgItemTextW(window, id, value.c_str());
        if (id == WR_PASSCODE) ShowWindow(GetDlgItem(window, id), value.empty() ? SW_HIDE : SW_SHOW);
    }
    void enable(int id, bool value) { EnableWindow(GetDlgItem(window, id), value); }
    void finish() {
        KillTimer(window, heartbeat);
        stop = true;
        if (!offer.grant.empty()) SecureZeroMemory(offer.grant.data(), offer.grant.size() * sizeof(wchar_t));
        EndDialog(window, 0);
    }
    void withdraw() {
        stop = true;
        closing = true;
        KillTimer(window, heartbeat);
        text(WR_PASSCODE, L"");
        text(WR_STATUS, L"Arrêt de l’assistance…");
        enable(WR_ALLOW, false);
        enable(IDCANCEL, false);
        if (worker.joinable()) return;
        if (offer.request.empty()) { finish(); return; }
        worker = std::thread([this] {
            guestRequest(address, offer, true);
            PostMessageW(window, completed, 1, 0);
        });
    }
    void begin(bool join) {
        if (worker.joinable() || closing || pending || sharing || !offer.request.empty()) return;
        anonymous = join;
        offer.code.clear();
        if (join) {
            wchar_t input[32]{};
            GetDlgItemTextW(window, WR_CODE, input, 32);
            for (const wchar_t c : input) {
                if (!c) break;
                if (c != L' ' && c != L'-') offer.code += c;
            }
            SecureZeroMemory(input, sizeof(input));
            if (offer.code.size() != 8 || offer.code.find_first_not_of(L"0123456789") != offer.code.npos) {
                text(WR_STATUS, L"Saisissez les huit chiffres communiqués par votre technicien.");
                SetFocus(GetDlgItem(window, WR_CODE));
                return;
            }
        }
        text(WR_CODE, L"");
        ShowWindow(GetDlgItem(window, WR_GUEST), SW_HIDE);
        ShowWindow(GetDlgItem(window, WR_CODE), SW_HIDE);
        SetFocus(GetDlgItem(window, IDCANCEL));
        poll();
    }
    void poll() {
        if (worker.joinable() || pending || closing || sharing) return;
        if (offer.request.empty()) {
            enable(WR_ALLOW, false);
            text(WR_STATUS, anonymous ? L"Vérification du code…" : L"Création du code…");
        }
        worker = std::thread([this] {
            response = guestRequest(address, offer);
            PostMessageW(window, completed, 0, 0);
        });
    }
    void result(bool terminal) {
        if (!worker.joinable()) return;
        worker.join();
        if (terminal) { finish(); return; }
        const bool first = offer.request.empty();
        if (first && response.status == 204) offer = std::move(response);
        if (closing) { withdraw(); return; }
        if (first && !offer.request.empty() && anonymous) {
            text(WR_STATUS, L"Code reconnu. Vérification de la disponibilité du technicien…");
            poll();
        } else if (first && !offer.request.empty()) {
            text(WR_STATUS, L"Communiquez ce code à votre support de confiance uniquement. Valable 5 minutes. Rien n’est partagé avant votre accord.");
            text(WR_PASSCODE, offer.code.substr(0,3) + L"   " + offer.code.substr(3,3) + L"   " + offer.code.substr(6));
            text(WR_ALLOW, L"En attente du support…");
            SetTimer(window, heartbeat, 1600, nullptr);
        } else if (first) {
            text(WR_STATUS, response.status == 429 ? L"Trop de demandes. Réessayez plus tard." :
                anonymous && response.status == 404 ? L"Code incorrect ou expiré. Vérifiez les huit chiffres avec le technicien." :
                L"Assistance indisponible. Vérifiez le serveur et votre connexion.");
            offer.code.clear();
            ShowWindow(GetDlgItem(window, WR_GUEST), SW_SHOW);
            ShowWindow(GetDlgItem(window, WR_CODE), SW_SHOW);
            enable(WR_ALLOW, true);
            SetFocus(GetDlgItem(window, WR_CODE));
        } else if (response.status != 204 || (response.state != L"waiting" && response.state != L"pending")) {
            KillTimer(window, heartbeat);
            text(WR_PASSCODE, L"");
            text(WR_STATUS, L"Code expiré, demande annulée ou connexion perdue. Fermez puis relancez l’assistance.");
            text(IDCANCEL, L"Fermer");
        } else if (response.state == L"pending" && (anonymous || !response.technician.empty())) {
            KillTimer(window, heartbeat);
            pending = true;
            text(WR_PASSCODE, L"");
            if (anonymous) response.technician = L"Technicien invité · identité non vérifiée";
            text(WR_STATUS, response.technician +
                 (anonymous ? L"\r\nAcceptez uniquement si vous avez contacté ce support. Refusez tout appel inattendu." : L"\r\nVérifiez votre interlocuteur.") +
                 L"\r\nPartager l’écran, le clavier et la souris pour 20 minutes au maximum ?");
            text(WR_ALLOW, L"Partager ce PC");
            text(IDCANCEL, L"Refuser");
            enable(WR_ALLOW, true);
            SetFocus(GetDlgItem(window, IDCANCEL));
            SetTimer(window, heartbeat, 120000, nullptr);
        }
    }
    void approve() {
        if (!pending || sharing || closing || worker.joinable()) return;
        pending = false;
        sharing = true;
        KillTimer(window, heartbeat);
        enable(WR_ALLOW, false);
        text(WR_ALLOW, L"Partage en cours");
        text(WR_STATUS, L"Écran, clavier et souris partagés avec " + response.technician +
             L". Fermez cette fenêtre pour arrêter immédiatement.");
        text(IDCANCEL, L"Arrêter");
        SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        worker = std::thread([this] {
            runGuest(address, offer.request, offer.grant, stop);
            guestRequest(address, offer, true);
            PostMessageW(window, completed, 1, 0);
        });
    }
    static INT_PTR CALLBACK proc(HWND wnd, UINT msg, WPARAM w, LPARAM l) {
        auto* p = reinterpret_cast<GuestDialog*>(GetWindowLongPtrW(wnd, DWLP_USER));
        if (msg == WM_INITDIALOG) {
            p = reinterpret_cast<GuestDialog*>(l);
            SetWindowLongPtrW(wnd, DWLP_USER, l);
            p->window = wnd;
            p->text(WR_TITLE, L"Serveur · " + std::wstring(p->address.begin(), p->address.end()));
            LOGFONTW spec{};
            GetObjectW(reinterpret_cast<HFONT>(SendMessageW(wnd, WM_GETFONT, 0, 0)), sizeof(spec), &spec);
            spec.lfHeight = spec.lfHeight * 3 / 2;
            spec.lfWeight = FW_BOLD;
            p->text(WR_PASSCODE, L"");
            SendDlgItemMessageW(wnd, WR_CODE, EM_SETLIMITTEXT, 20, 0);
            p->font = CreateFontIndirectW(&spec);
            SendDlgItemMessageW(wnd, WR_CODE, WM_SETFONT, reinterpret_cast<WPARAM>(p->font), TRUE);
            SendDlgItemMessageW(wnd, WR_PASSCODE, WM_SETFONT, reinterpret_cast<WPARAM>(p->font), TRUE);
            return TRUE;
        }
        if (!p) return FALSE;
        switch (msg) {
        case WM_DESTROY:
            p->stop = true;
            if (p->worker.joinable()) p->worker.join();
            if (p->font) DeleteObject(p->font);
            return TRUE;
        case WM_CLOSE: if (!p->closing) p->withdraw(); return TRUE;
        case WM_TIMER:
            if (w == heartbeat) { if (p->pending) p->withdraw(); else p->poll(); }
            return TRUE;
        case completed: p->result(w != 0); return TRUE;
        case WM_COMMAND:
            if (LOWORD(w) == IDCANCEL) { if (!p->closing) p->withdraw(); return TRUE; }
            if (LOWORD(w) == WR_GUEST && HIWORD(w) == BN_CLICKED) { p->begin(false); return TRUE; }
            if (LOWORD(w) == WR_ALLOW && HIWORD(w) == BN_CLICKED && IsWindowEnabled(GetDlgItem(wnd, WR_ALLOW))) {
                if (p->pending) p->approve(); else p->begin(true);
                return TRUE;
            }
        }
        return FALSE;
    }
};
