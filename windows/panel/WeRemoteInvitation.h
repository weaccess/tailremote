#pragma once
#include <memory>
#include <string>
#include <string_view>
#include <quirc.h>

namespace tv::weremote {
struct Invitation {
    std::wstring server, code;

    static bool validServer(std::wstring_view value) {
        const auto sep = value.find(L':');
        auto dns = value.substr(0, sep);
        if (dns.empty() || dns.size() > 253 || dns.find(L'.') == dns.npos ||
            dns.find_first_not_of(L"abcdefghijklmnopqrstuvwxyz0123456789-.") != dns.npos) return false;
        while (true) {
            const auto dot = dns.find(L'.');
            const auto label = dns.substr(0, dot);
            if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
            if (dot == dns.npos) {
                if (label.front() < 'a' || label.front() > 'z') return false;
                break;
            }
            dns.remove_prefix(dot + 1);
        }
        if (sep == value.npos) return true;
        const auto port = value.substr(sep + 1);
        if (port.empty() || port.size() > 5 || port[0] == '0' || port.find_first_not_of(L"0123456789") != port.npos) return false;
        return port.size() < 5 || port <= L"65535";
    }

    bool parse(std::wstring_view raw) {
        constexpr std::wstring_view prefix = L"WR1|windows|";
        if (!raw.starts_with(prefix)) return false;
        raw.remove_prefix(prefix.size());
        const auto split = raw.find(L'|');
        if (split == raw.npos || !validServer(raw.substr(0, split))) return false;
        const auto token = raw.substr(split + 1);
        if (token.size() != 64 || token.find_first_not_of(L"0123456789abcdef") != token.npos) return false;
        server.assign(raw.substr(0, split));
        code.assign(token);
        return true;
    }

    // One cropped QR image, selected by the user. No camera, network or file access.
    bool decode(const unsigned char* bgra, int width, int height) {
        if (!bgra || width < 40 || height < 40 || width > 2048 || height > 2048) return false;
        std::unique_ptr<quirc, decltype(&quirc_destroy)> scanner(quirc_new(), quirc_destroy);
        if (!scanner || quirc_resize(scanner.get(), width, height) != 0) return false;
        auto gray = quirc_begin(scanner.get(), nullptr, nullptr);
        for (int i = 0; i < width * height; ++i, bgra += 4)
            gray[i] = static_cast<unsigned char>((bgra[0] + 2 * bgra[1] + bgra[2]) / 4);
        quirc_end(scanner.get());
        if (quirc_count(scanner.get()) != 1) return false;
        quirc_code symbol{};
        quirc_data payload{};
        quirc_extract(scanner.get(), 0, &symbol);
        if (quirc_decode(&symbol, &payload) != QUIRC_SUCCESS || payload.payload_len < 1 || payload.payload_len > 336)
            return false;
        return parse(std::wstring(payload.payload, payload.payload + payload.payload_len));
    }
};
}
