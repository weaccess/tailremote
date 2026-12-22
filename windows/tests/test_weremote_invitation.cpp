#include "../panel/WeRemoteInvitation.h"

int main() {
    tv::weremote::Invitation parsed;
    const std::wstring token(64, L'a');
    const auto prefix = L"WR1|windows|" + token + L"|";
    if (!parsed.parse(prefix + L"https://directory.client.test:8443") ||
        parsed.server != L"directory.client.test:8443" || parsed.code != token) return 1;
    if (!parsed.parse(prefix + L"https://directory.remote.weaccess.pro") || parsed.server != L"directory.remote.weaccess.pro") return 2;
    for (auto host : {L"127.0.0.1", L"https://example.org", L"a.b@evil.test", L"a.b#t", L"a.b/t", L"a.b:65536",
                      L"a.b:0", L"a.b:", L"a.b:01", L"example", L"ab..cd", L"a-.b", L"a.-b", L"a.b|c.d", L"a.b?x"})
        if (parsed.parse(prefix + L"https://" + host)) return 3;
    if (parsed.parse(prefix + L"http://a.b") || parsed.parse(L"WR1|android|" + token + L"|https://a.b") ||
        parsed.parse(L"WR1|windows|" + token + L"a|https://a.b")) return 4;
    return 0;
}
