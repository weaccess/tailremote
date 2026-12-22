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

    bool parse(std::wstring_view raw) {
        constexpr std::wstring_view prefix = L"WR1|windows|";
        if (!raw.starts_with(prefix)) return false;
        raw.remove_prefix(prefix.size());
        // The only URL is at the end. No secret in its path, query or fragment.
        constexpr std::wstring_view separator = L"|https://";
        if (raw.size() <= 64 || !raw.substr(64).starts_with(separator)) return false;
        const auto token = raw.substr(0, 64);
        const auto host = raw.substr(64 + separator.size());
        if (!validServer(host) || token.find_first_not_of(L"0123456789abcdef") != token.npos) return false;
        server.assign(host);
        code.assign(token);
        return true;
    }
};
}
