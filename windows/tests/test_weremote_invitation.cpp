#include "../host/weremote/Invitation.h"

int main() {
    using tv::weremote::Invitation;
    Invitation parsed;
    const std::wstring token = L"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
    // Cross-language fixture for the console, including a non-default port.
    const std::wstring valid = L"WR2-aHR0cHM6Ly9kaXJlY3RvcnkuY2xpZW50LnRlc3Q6ODQ0MwAAAQIDBAUGBwgJCgsMDQ4PEBESExQVFhcYGRobHB0eHw";
    if (!parsed.parse(valid) || parsed.server != L"directory.client.test:8443" || parsed.code != token) return 1;
    if (parsed.parse(valid + L"=") || !parsed.server.empty() || !parsed.code.empty()) return 2;
    if (parsed.parse(token) || parsed.parse(L"WR1|windows|" + token + L"|https://directory.test") ||
        parsed.parse(valid.substr(0,valid.size()-1)) || parsed.parse(L"WR2-") ||
        parsed.parse(valid + L"\n") || parsed.parse(std::wstring(405,L'A'))) return 3;
    if (parsed.parse(L"WR2-aHR0cDovL2RpcmVjdG9yeS50ZXN0AAABAgMEBQYHCAkKCwwNDg8QERITFBUWFxgZGhscHR4f") ||
        parsed.parse(L"WR2-aHR0cHM6Ly9kaXJlY3RvcnkudGVzdEBldmlsLnRlc3QAAAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8")) return 4;
    for (auto host : {L"127.0.0.1", L"https://example.org", L"a.b@evil.test", L"a.b#t", L"a.b/t", L"a.b:65536",
                      L"a.b:0", L"a.b:", L"a.b:01", L"example", L"ab..cd", L"a-.b", L"a.-b", L"a.b|c.d", L"a.b?x"})
        if (Invitation::validServer(host)) return 5;
    return 0;
}
