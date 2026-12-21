#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#include "Control.h"
#include "VideoProfile.h"
#include "rtc/Session.h"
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

void exchange(HINTERNET ws, std::atomic_bool& stop) {
    std::string offer, answer, err;
    if (!receive(ws, offer, true) || stop || offer.rfind("v=0\r\n", 0) != 0 ||
        offer.find('\0') != offer.npos || offer.find("candidate:") != offer.npos) return;
    auto screens = displays();
    auto primary = std::find_if(screens.begin(), screens.end(),
        [](const Display& d) { return d.primary && !d.window; });
    if (primary == screens.end() || stop) return;
    Rtc rtc;
    const auto profile = takeVideoProfile(offer);
    Session session(rtc, *primary, 30, profile.bitrate, true);
    session.restrictToInteractiveInput();
    if (!session.valid() || !session.answer(offer, "127.0.0.1", false, answer, err, "auto",
            offer.find("H265/") != offer.npos ? "H265" : "H264", false,
            profile.hevcLevel, profile.width, profile.height) || stop) return;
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
    DWORD timeout = 150;
    if (udp.fd == INVALID_SOCKET ||
        setsockopt(udp.fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof timeout) ||
        connect(udp.fd, reinterpret_cast<sockaddr*>(&peer), sizeof peer) ||
        WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                             answer.data(), static_cast<DWORD>(answer.size()))) return;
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
void controlSocket(HINTERNET ws, std::atomic_bool& stop) {
    auto deadline = GetTickCount64() + 60000;
    std::thread watchdog([&] {
        while (!stop && GetTickCount64() < deadline) Sleep(50);
        stop = true;
        WinHttpCloseHandle(ws);
    });
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) == 0) {
        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
            exchange(ws, stop);
            CoUninitialize();
        }
        WSACleanup();
    }
    stop = true;
    watchdog.join();
}
} // namespace tv::weremote
