#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#include "Control.h"
#include "Lock.h"
#include "VideoProfile.h"
#include "rtc/Session.h"
#include "Clipboard.h"
#include <deque>
#include <algorithm>
#include <objbase.h>
#include <sstream>
#include <thread>

namespace tv::weremote {
namespace {
// The remote end never chooses a target. Read the port exclusively from
// the SDP produced by our own Session, and require a loopback candidate.
int localPort(const std::string& answer) {
    std::istringstream lines(answer);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("a=candidate:", 0) != 0) continue;
        std::istringstream f(line);
        std::string foundation, proto, ip, typ, kind;
        unsigned component, priority, port;
        if (f >> foundation >> component >> proto >> priority >> ip >> port >> typ >> kind &&
            component == 1 && proto == "udp" && ip == "127.0.0.1" &&
            typ == "typ" && kind == "host" && port >= 1024 && port <= 65535) return int(port);
    }
    return 0;
}

bool receive(HINTERNET ws, std::string& data, bool text) {
    data.clear();
    char block[4096];
    for (;;) {
        DWORD n{};
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
        if (WinHttpWebSocketReceive(ws, block, sizeof block, &n, &type) ||
            data.size() + n > (text ? 65535u : 2048u)) return false;
        data.append(block, n);
        if (type == (text ? WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE :
                            WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE)) return !data.empty();
        if (type != (text ? WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE :
                            WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE)) return false;
    }
}

// Do not run clipboard, audio or display operations on TailRTC's I/O thread.
// The queue and the permission snapshot live for one approved session only.
struct ViewerCommands {
    struct Command { std::string text; DWORD before; };
    const bool allowClipboard;
    explicit ViewerCommands(bool allowed) : allowClipboard(allowed) {}
    std::mutex mutex;
    std::deque<Command> pending;

    void enqueue(std::string_view msg) {
        if (msg.size() > maxText + 16 || msg.find('\0') != msg.npos) return;
        std::lock_guard lock(mutex);
        // Observe the sequence before the following ordered Ctrl+C key event.
        if (pending.size() < 8) pending.push_back({std::string(msg),
            allowClipboard && msg == "wr:copy" ? GetClipboardSequenceNumber() : DWORD{}});

    }

    void run(Session& session, const std::vector<Display>& screens, Permissions allow, VideoProfile profile,
             const std::atomic_bool& stop, std::stop_token token) {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::unique_ptr<Transfer> clipboard;
        // Report only the mode actually configured for this session. Old viewers
        // ignore the separate capability message and keep the normal profile.
        auto videoMode = [&] {
            if (!tailVisionEnabled()) return;
            session.sendMessage(session.stats->motionLimit.load() != 0
                ? "wr:tailvision:saver" : "wr:tailvision:normal");
        };
        auto info = [&] {
            auto current = session.currentDisplayId();
            std::string list = "wr:info:" + std::to_string(allow.audio) + "," + std::to_string(allow.clipboard);
            for (const auto& screen : screens) {
                const RECT& r = screen.bounds;
                list += "," + std::to_string(r.right-r.left) + "x" + std::to_string(r.bottom-r.top)
                        + (screen.id == current ? "*" : "");
            }
            session.sendMessage(list);
            session.sendMessage("wr:quality:" + profile.mode);
            videoMode();
            if (allowClipboard) session.sendMessage("wr:shortcuts");
        };
        while (!stop && !token.stop_requested()) {
            Command item{};
            {
                std::lock_guard lock(mutex);
                if (!pending.empty()) {
                    item = std::move(pending.front());
                    pending.pop_front();
                }
            }
            const auto& msg = item.text;
            if (msg.empty()) { Sleep(20); continue; }
            if (msg == "wr:list") {
                info();
            } else if (msg.starts_with("wr:quality:")) {
                auto next = profile;
                if (!next.select(std::string_view(msg).substr(sizeof("wr:quality:") - 1)) ||
                    (next.mode != profile.mode && !session.updateStream({}, next.bitrate(), {}, nullptr, next.bounds()))) {
                    session.sendMessage("wr:error:quality");
                } else {
                    profile = next;
                    session.sendMessage("wr:quality:" + profile.mode);
                }
            } else if (tailVisionEnabled() && (msg == "wr:tailvision:normal" || msg == "wr:tailvision:saver")) {
                if (session.updateStream({}, {}, {}, nullptr, {}, msg == "wr:tailvision:saver")) {
                    videoMode();
                } else {
                    session.sendMessage("wr:error:tailvision");
                }
            } else if (msg.starts_with("wr:display:")) {
                bool switched = false;
                for (size_t i = 0; i < screens.size(); ++i) {
                    if (msg == "wr:display:" + std::to_string(i) && !stop) {
                        switched = session.switchDisplay(screens[i], {}, {});
                        break;
                    }
                }
                if (!switched) session.sendMessage("wr:error:display");
                info();
            } else if (allow.audio && (msg == "wr:audio:1" || msg == "wr:audio:0")) {
                bool enabled = msg.back() == '1';
                session.sendMessage(session.setViewerAudio(enabled) ? msg : "wr:error:audio");
            } else if (allowClipboard && (msg == "wr:copy" || msg == "wr:read" || msg.starts_with("wr:write:"))) {
                if (!clipboard) clipboard = std::make_unique<Transfer>();
                auto reply = transferText(*clipboard, msg, item.before, stop);
                if (!reply.empty() && !stop) session.sendMessage(reply);
            }
        }
        clipboard.reset();
        if (SUCCEEDED(com)) CoUninitialize();
    }
};

void exchange(HINTERNET ws, std::atomic_bool& stop, Permissions permissions) {
    std::string offer, answer, err;
    if (!receive(ws, offer, true) || stop || offer.rfind("v=0\r\n", 0) != 0 ||
        offer.find('\0') != offer.npos || offer.find("candidate:") != offer.npos) return;
    auto screens = displays();
    std::erase_if(screens, [](const Display& d) { return d.window != nullptr; });
    auto primary = std::find_if(screens.begin(), screens.end(),
        [](const Display& d) { return d.primary && !d.window; });
    if (primary == screens.end() || stop) return;
    // SDP alone cannot restrict the UDP listener to the local relay.
    Rtc rtc(Rtc::Binding::Loopback);
    const auto profile = takeVideoProfile(offer);
    ViewerCommands tools(permissions.clipboard);
    Session session(rtc, *primary, 30, profile.bitrate(), true);
    if (permissions.lockSession) session.limitToLockScreen(permissions.lockSession);
    session.restrictToInteractiveInput([&](std::string_view msg) { tools.enqueue(msg); });
    if (!session.valid() || !session.answer(offer, {"127.0.0.1"}, false, answer, err, "auto",
            offer.find("H265/") != offer.npos ? "H265" : "H264", false,
            profile.hevcLevel, profile.bounds().width, profile.bounds().height) || stop) return;
    int port = localPort(answer);
    if (!port) return;
    struct Socket {
        SOCKET fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        ~Socket() { if (fd != INVALID_SOCKET) closesocket(fd); }
    } udp;
    sockaddr_in peer{};
    peer.sin_family = AF_INET;
    peer.sin_port = htons(static_cast<u_short>(port));
    peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sockaddr_in local = peer;
    local.sin_port = 0;
    DWORD timeout = 150;
    if (udp.fd == INVALID_SOCKET ||
        setsockopt(udp.fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof timeout) ||
        bind(udp.fd, reinterpret_cast<sockaddr*>(&local), sizeof local) ||
        connect(udp.fd, reinterpret_cast<sockaddr*>(&peer), sizeof peer) ||
        WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                             answer.data(), static_cast<DWORD>(answer.size()))) return;
    std::jthread commands([&](std::stop_token token) {
        tools.run(session, screens, permissions, profile, stop, token);
    });
    std::thread outgoing([&] {
        char packet[2048];
        while (!stop) {
            int n = recv(udp.fd, packet, sizeof packet, 0);
            if (n < 0 && WSAGetLastError() == WSAETIMEDOUT) continue;
            if (n <= 0 || stop || WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                                                       packet, n)) break;
        }
        stop = true;
    });
    std::string packet;
    while (!stop && receive(ws, packet, false) && !stop) {
        int n = static_cast<int>(packet.size());
        if (send(udp.fd, packet.data(), n, 0) != n) break;
    }
    stop = true;
    outgoing.join();
}
} // namespace

// Takes ownership of the upgraded socket. A local stop also interrupts a
// blocked receive when the network fails. No connection is ever retried.
void controlSocket(HINTERNET ws, std::atomic_bool& stop, Permissions permissions) {
    // Never start optional sharing on the lock host. If the desktop locks
    // mid-session, stop here without waiting for the next directory poll.
    if (permissions.lockSession || ((permissions.audio || permissions.clipboard) && !unlockedDesktop())) {
        permissions.audio = permissions.clipboard = false;
    }
    std::thread watchdog([&] {
        while (!stop) {
            if (permissions.lockSession && (!lockedConsole(permissions.lockSession) || !lockEnabled())) break;
            if ((permissions.audio || permissions.clipboard) && !unlockedDesktop()) break;
            Sleep(50);
        }
        stop = true;
        WinHttpCloseHandle(ws);
    });
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) == 0) {
        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
            exchange(ws, stop, permissions);
            CoUninitialize();
        }
        WSACleanup();
    }
    stop = true;
    watchdog.join();
}
} // namespace tv::weremote
