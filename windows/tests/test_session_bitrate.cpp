#include "rtc/Session.h"
#include "weremote/VideoProfile.h"
#include <winsock2.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            std::abort();                                                                          \
        }                                                                                          \
    } while (0)

namespace tv {

struct SessionBitrateTestAccess {
    static void startVideo(Session& s) {
        s.rateConfigured_ = true;
        s.startVideoLocked(VideoCodec::H264, H264Profile::Baseline, CaptureFitPolicy{});
    }
    static void onTargetBitrate(Session& s, uint32_t bps) {
        Session::onTargetBitrateCb(&s, bps);
    }
    static int videoTarget(Session& s) {
        std::lock_guard lock(s.videoMutex_);
        CHECK(s.video_ != nullptr);
        return s.video_->targetBitrate();
    }
    static int lastTarget(Session& s) {
        std::lock_guard lock(s.videoMutex_);
        return s.lastTargetBitrate_;
    }
    static int maxLimit(Session& s) {
        std::lock_guard lock(s.videoMutex_);
        return s.maxBitrateLimit_;
    }
    static bool acceptsInput(const Session& s, uint8_t op) {
        return s.acceptsBinaryInput(op);
    }
    static void onDataChannelMessage(Session& s, const uint8_t* data, size_t len) {
        Session::onDataChannelMessageCb(&s, data, len);
    }
    static void onDisconnected(Session& s) {
        Session::onDisconnectedCb(&s);
    }
};

} // namespace tv

namespace {

tv::Display makeTestDisplay() {
    tv::Display d{};
    d.id = "test-display";
    d.name = L"Test Display";
    d.bounds = RECT{0, 0, 1920, 1080};
    return d;
}

} // namespace

int main() {
    WSADATA wsa{};
    const int wsaRc = WSAStartup(MAKEWORD(2, 2), &wsa);
    CHECK(wsaRc == 0);

    tv::Rtc rtc;

    // WeRemote keeps its control namespace and the original input subset.
    {
        unsigned events = 0;
        std::vector<std::string> commands;
        tv::Session s(rtc, makeTestDisplay(), 30, 4000000, false,
            [](void* ctx, UINT count, const INPUT*) { *static_cast<unsigned*>(ctx) += count; }, &events);
        CHECK(s.valid());
        CHECK(tv::SessionBitrateTestAccess::acceptsInput(s, TR_WIRE_OP_TOUCH));
        s.restrictToInteractiveInput([&](std::string_view msg) { commands.emplace_back(msg); });
        for (int op = 0; op <= 255; ++op) {
            CHECK(tv::SessionBitrateTestAccess::acceptsInput(s, static_cast<uint8_t>(op)) ==
                  (op >= TR_WIRE_OP_MOUSE_MOVE && op <= TR_WIRE_OP_KEY_UP));
        }
        auto send = [&](std::string_view msg) {
            tv::SessionBitrateTestAccess::onDataChannelMessage(
                s, reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
        };
        send("wr:list");
        send("wr:display:1");
        send("wr:read");
        send("wr:quality:native");
        send("unrelated");
        CHECK(commands.size() == 4 && commands[0] == "wr:list" &&
              commands[1] == "wr:display:1" && commands[2] == "wr:read" && commands[3] == "wr:quality:native");
        const uint8_t text[] = {7, 1, 0, 'A'};
        tv::SessionBitrateTestAccess::onDataChannelMessage(s, text, sizeof(text));
        CHECK(events == 0);
        const uint8_t key[] = {5, 0, 0, 4, 'K', 'e', 'y', 'A'};
        tv::SessionBitrateTestAccess::onDataChannelMessage(s, key, sizeof(key));
        CHECK(events > 0);
        s.stats->forceKeyFrame.store(false);
        send("request-keyframe");
        CHECK(s.stats->forceKeyFrame.load());
        tv::SessionBitrateTestAccess::onDisconnected(s);
        send("wr:list");
        CHECK(commands.size() == 4);
    }

    // 1. Concurrent BWE callbacks and stream reconfigurations stay consistent.
    {
        tv::Session s(rtc, makeTestDisplay(), 60, 25000000);
        CHECK(s.valid());
        tv::SessionBitrateTestAccess::startVideo(s);

        std::atomic<bool> start{false};
        std::thread bweThread([&] {
            while (!start.load(std::memory_order_acquire)) {}
            for (int i = 0; i < 4000; ++i) {
                const uint32_t bps = 500000u + static_cast<uint32_t>((i * 7919) % 39500000);
                tv::SessionBitrateTestAccess::onTargetBitrate(s, bps);
            }
        });
        std::thread cfgThread([&] {
            while (!start.load(std::memory_order_acquire)) {}
            for (int i = 0; i < 4000; ++i) {
                const int fps = (i % 3 == 0) ? 30 : ((i % 3 == 1) ? 60 : 120);
                const int cap = 1000000 + ((i * 104729) % 49000000);
                const bool ok = s.updateStream(fps, cap);
                CHECK(ok);
            }
        });
        start.store(true, std::memory_order_release);
        bweThread.join();
        cfgThread.join();

        const int target = tv::SessionBitrateTestAccess::videoTarget(s);
        const int last = tv::SessionBitrateTestAccess::lastTarget(s);
        const int limit = tv::SessionBitrateTestAccess::maxLimit(s);
        CHECK(target == last);
        CHECK(target >= 300000 && target <= limit);
    }

    // 2. Disconnect releases held keys and mouse buttons immediately and ignores subsequent input.
    {
        struct Sink {
            std::mutex m;
            std::vector<INPUT> events;
            static void cb(void* ctx, UINT count, const INPUT* ev) {
                auto* self = static_cast<Sink*>(ctx);
                std::lock_guard lock(self->m);
                for (UINT i = 0; i < count; ++i) self->events.push_back(ev[i]);
            }
        } sink;
        {
            tv::Session s(rtc, makeTestDisplay(), 60, 25000000, false, &Sink::cb, &sink);
            CHECK(s.valid());
            const uint8_t keyDown[] = {0x05u, 0u, 0u, 4u, 'K', 'e', 'y', 'A'};
            const uint8_t btnDown[] = {0x02u, 0u, 0u, 0x00u, 0x80u, 0x00u, 0x80u, 0u, 0u, 0u, 0u};
            tv::SessionBitrateTestAccess::onDataChannelMessage(s, keyDown, sizeof(keyDown));
            tv::SessionBitrateTestAccess::onDataChannelMessage(s, btnDown, sizeof(btnDown));
            {
                std::lock_guard lock(sink.m);
                sink.events.clear();
            }
            tv::SessionBitrateTestAccess::onDisconnected(s);
            bool sawKeyUp = false, sawBtnUp = false;
            {
                std::lock_guard lock(sink.m);
                for (const auto& ev : sink.events) {
                    if (ev.type == INPUT_KEYBOARD && (ev.ki.dwFlags & KEYEVENTF_KEYUP)) sawKeyUp = true;
                    if (ev.type == INPUT_MOUSE && (ev.mi.dwFlags & MOUSEEVENTF_LEFTUP)) sawBtnUp = true;
                }
                sink.events.clear();
            }
            CHECK(sawKeyUp && sawBtnUp);
            tv::SessionBitrateTestAccess::onDataChannelMessage(s, keyDown, sizeof(keyDown));
            {
                std::lock_guard lock(sink.m);
                CHECK(sink.events.empty());
            }
        }
        // Destruction emits no duplicate releases.
        std::lock_guard lock(sink.m);
        CHECK(sink.events.empty());
    }

    // 3. Session::answer advertises both IPv4 and IPv6 candidates on initial offer and renegotiation.
    {
        tv::Session s(rtc, makeTestDisplay(), 60, 25000000);
        CHECK(s.valid());
        const std::string offerVideo =
            "v=0\r\n"
            "o=- 7001 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 0\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 104\r\n"
            "c=IN IP4 127.0.0.1\r\n"
            "a=ice-ufrag:winufrag\r\n"
            "a=ice-pwd:winpassword1234567890123\r\n"
            "a=fingerprint:sha-256 11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00\r\n"
            "a=setup:active\r\n"
            "a=mid:0\r\n"
            "a=recvonly\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:104 H264/90000\r\n"
            "a=fmtp:104 packetization-mode=1;profile-level-id=42e01f\r\n";
        const std::string offerWithAudio = offerVideo +
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 127.0.0.1\r\n"
            "a=ice-ufrag:winufrag\r\n"
            "a=ice-pwd:winpassword1234567890123\r\n"
            "a=fingerprint:sha-256 11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00\r\n"
            "a=setup:active\r\n"
            "a=mid:1\r\n"
            "a=recvonly\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:111 opus/48000/2\r\n";
        // A WeRemote loopback session can change the TailVision budget in place
        // without renegotiating, and restore the original 50 Mbps ceiling.
        {
            tv::Rtc local(tv::Rtc::Binding::Loopback);
            tv::Session viewer(local, makeTestDisplay(), 30, 50000000, true);
            viewer.restrictToInteractiveInput([](std::string_view) {});
            std::string answer, err;
            CHECK(viewer.valid());
            CHECK(viewer.answer(offerVideo, {"127.0.0.1"}, false, answer, err));
            CHECK(answer.find("a=candidate:") != std::string::npos);
            CHECK(answer.find(" 127.0.0.1 ") != std::string::npos);
            CHECK(viewer.stats->motionLimit.load() == 0);
            CHECK(viewer.updateStream({}, {}, {}, nullptr, {}, true));
            const int cap = tv::SessionBitrateTestAccess::maxLimit(viewer);
            CHECK(cap >= 300000 && cap <= 3000000);
            CHECK(viewer.stats->motionLimit.load() > 0);
            tv::weremote::VideoProfile profile;
            profile.automatic = {2560, 1440};
            auto apply = [&](const char* mode, uint64_t expected) {
                CHECK(profile.select(mode));
                CHECK(viewer.updateStream({}, profile.bitrate(), {}, nullptr, profile.bounds()));
                CHECK(viewer.stats->maxSize.load() == expected);
            };
            apply("native", 0);
            CHECK(viewer.stats->motionLimit.load() > 0);
            CHECK(tv::SessionBitrateTestAccess::maxLimit(viewer) <= 3000000);
            CHECK(viewer.updateStream({}, {}, {}, nullptr, {}, false));
            apply("eco", (uint64_t(1920) << 32) | 1080);
            CHECK(tv::SessionBitrateTestAccess::maxLimit(viewer) == 4000000);
            apply("auto", (uint64_t(2560) << 32) | 1440);
            CHECK(tv::SessionBitrateTestAccess::maxLimit(viewer) == 50000000);
            apply("native", 0);
            CHECK(viewer.updateStream({}, {}, {}, nullptr, {}, true));
            CHECK(viewer.updateStream({}, {}, {}, nullptr, {}, false));
            CHECK(tv::SessionBitrateTestAccess::maxLimit(viewer) == 50000000);
            CHECK(viewer.stats->motionLimit.load() == 0);
        }
        const std::vector<std::string> dualIps = {"100.64.0.10", "fd7a:115c:a1e0::10"};
        std::string sdp1, err1;
        CHECK(s.answer(offerVideo, dualIps, false, sdp1, err1));
        const size_t pos4a = sdp1.find("a=candidate:");
        const size_t ip4a = sdp1.find("100.64.0.10 ", pos4a);
        const size_t ip6a = sdp1.find("fd7a:115c:a1e0::10 ", pos4a);
        CHECK(sdp1.find("c=IN IP4 100.64.0.10") != std::string::npos);
        CHECK(ip4a != std::string::npos && ip6a != std::string::npos && ip4a < ip6a);

        std::string sdp2, err2;
        CHECK(s.answer(offerWithAudio, dualIps, true, sdp2, err2));
        const size_t pos4b = sdp2.find("a=candidate:");
        const size_t ip4b = sdp2.find("100.64.0.10 ", pos4b);
        const size_t ip6b = sdp2.find("fd7a:115c:a1e0::10 ", pos4b);
        CHECK(sdp2.find("c=IN IP4 100.64.0.10") != std::string::npos);
        CHECK(ip4b != std::string::npos && ip6b != std::string::npos && ip4b < ip6b);
    }

    // 4. Stop and destruction release the capture callback on rapid restarts.
    for (int i = 0; i < 16; ++i) {
        auto lifetime = std::make_shared<int>();
        {
            tv::Loopback loopback;
            loopback.start([lifetime](const uint8_t*, size_t, uint32_t) {});
            CHECK(loopback.running());
            loopback.start({});
            CHECK(lifetime.use_count() > 1);
            loopback.stop();
            CHECK(!loopback.running());
            CHECK(lifetime.use_count() == 1);
            loopback.start([lifetime](const uint8_t*, size_t, uint32_t) {});
            CHECK(loopback.running());
        }
        CHECK(lifetime.use_count() == 1);
    }

    WSACleanup();
    std::printf("test_session_bitrate: all tests passed\n");
    return 0;
}
