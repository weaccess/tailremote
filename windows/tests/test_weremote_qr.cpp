#include "../panel/WeRemoteInvitation.h"
#include "../../shared/MiniQr.h"
#include <vector>

int main() {
    using tv::weremote::Invitation;
    Invitation qr;
    const std::wstring token(64, L'a');
    const std::wstring value = L"WR1|windows|directory.client.test:8443|" + token;
    if (!qr.parse(value) || qr.server != L"directory.client.test:8443" || qr.code != token) return 1;
    for (auto host : {L"127.0.0.1", L"https://example.org", L"a.b@evil.test", L"a.b#t", L"a.b/t", L"a.b:65536",
                      L"a.b:0", L"a.b:", L"a.b:01", L"example", L"ab..cd", L"a-.b", L"a.-b", L"a.b|c.d"})
        if (qr.parse(std::wstring(L"WR1|windows|") + host + L"|" + token)) return 2;
    if (qr.parse(L"WR1|android|a.b|" + token) || qr.parse(value + L"a") || qr.parse(value.substr(0, value.size()-1))) return 3;
    const std::string text(value.begin(), value.end());
    uint8_t modules[MINIQR_BUF_LEN]{};
    if (!miniqr_encode(reinterpret_cast<const uint8_t*>(text.data()), text.size(), modules)) return 4;
    int side = (miniqr_getSize(modules) + 8) * 5;
    std::vector<unsigned char> image(side * side * 4, 255);
    for (int y = 0; y < side; y++)
        for (int x = 0; x < side; x++)
            if (miniqr_getModule(modules, x/5 - 4, y/5 - 4))
                for (int i = 0; i < 3; i++) image[(y*side+x)*4+i] = 0;
    Invitation decoded;
    if (!decoded.decode(image.data(), side, side) || decoded.server != L"directory.client.test:8443" || decoded.code != token) return 5;
    return 0;
}
