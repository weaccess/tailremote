#pragma once
#include <string>
#include <string_view>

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

    // WR2- + unpadded base64url(HTTPS origin, NUL, 32 random bytes).
    // This is transport encoding only. Always show the decoded destination
    // and ask the user to confirm it before making a connection.
    static constexpr size_t maxSize = 404;
    bool parse(std::wstring_view raw) {
        server.clear();
        code.clear();
        constexpr std::wstring_view alphabet =
            L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
        if (!raw.starts_with(L"WR2-") || raw.size() > maxSize || raw.size() % 4 == 1) return false;
        std::wstring decoded;
        unsigned bits = 0, pending = 0;
        for (auto c : raw.substr(4)) {
            const auto idx = alphabet.find(c);
            if (idx == alphabet.npos) return false;
            pending = (pending << 6) | static_cast<unsigned>(idx);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                decoded.push_back(static_cast<wchar_t>(pending >> bits));
                pending &= (1u << bits) - 1;
            }
        }
        constexpr std::wstring_view scheme = L"https://";
        constexpr size_t tokenSize = 32;
        if (pending || !decoded.starts_with(scheme) || decoded.size() <= scheme.size()+1+tokenSize)
            return false;
        const auto sep = decoded.size()-tokenSize-1;
        const auto host = std::wstring_view(decoded).substr(scheme.size(),sep-scheme.size());
        if (decoded[sep] != 0 || !validServer(host)) return false;
        constexpr wchar_t hex[] = L"0123456789abcdef";
        for (auto byte : std::wstring_view(decoded).substr(sep+1)) {
            code.push_back(hex[byte >> 4]);
            code.push_back(hex[byte & 15]);
        }
        server.assign(host);
        return true;
    }
};
}
