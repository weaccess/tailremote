// Foreground-only local diagnostic. No directory, signaling, file or viewer.
#include "WeRemoteDialog.h"
#include "media/Encoder.h"
#include <algorithm>
#include <objbase.h>

namespace tv::weremote {
namespace {
std::wstring checkFrame() {
    auto screens = displays();
    auto primary = std::find_if(screens.begin(), screens.end(),
                                [](const Display& d) { return d.primary && !d.window; });
    if (primary == screens.end()) return L"Écran principal introuvable.";
    auto desktop = Desktop::create(*primary);
    if (!desktop) return L"Impossible de démarrer la capture locale.";
    CaptureResult result = CaptureResult::Timeout;
    for (int i = 0; i < 15 && result == CaptureResult::Timeout; ++i)
        result = desktop->captureFrame(100);
    if (result != CaptureResult::Frame || (!desktop->texture() && !desktop->nv12Data()))
        return L"Aucune image disponible. Vérifiez la session Windows et réessayez.";

    const int width = desktop->width(), height = desktop->height();
    for (auto codec : {VideoCodec::H265, VideoCodec::H264}) {
        std::string backend;
        auto key = std::make_shared<std::atomic_bool>(false);
        auto encoder = desktop->texture()
            ? selectEncoder(desktop->texture(), primary->vendor, codec, 30, 4000000, backend, {})
            : selectNv12Encoder(width, height, codec, 30, 4000000, backend, {});
        if (!encoder) continue;
        encoder->setPacketCallback([key](const EncodedPacket& packet) {
            if (packet.key && packet.size && packet.data) key->store(true);
        });
        // Repeat the same still for encoders that buffer their first frames.
        for (int i = 0; i < 8 && !key->load(); ++i) {
            bool ok = desktop->texture()
                ? encoder->encode(desktop->texture(), i * 3000, i == 0)
                : encoder->encodeNv12(desktop->nv12Data(), i * 3000, i == 0);
            if (!ok) break;
        }
        encoder->drain(1000);
        encoder->setPacketCallback({});
        if (key->load()) {
            return L"Image clé produite en " + std::wstring(codec == VideoCodec::H265 ? L"H.265" : L"H.264 (repli)") +
                   L"\n" + std::to_wstring(width) + L" × " + std::to_wstring(height) +
                   L" · " + std::wstring(backend.begin(), backend.end()) + L"\nAucune image enregistrée ni envoyée.";
        }
    }
    return L"Capture réussie, mais aucune image clé H.265 ou H.264 produite.";
}
} // namespace

int videoTest() {
    constexpr wchar_t title[] = L"WeRemote — Test vidéo local";
    if (MessageBoxW(nullptr, L"Capturer une image de votre écran principal pour tester l’encodage vidéo ?\n"
                    L"L’image restera en mémoire sur ce PC. Aucun partage ni enregistrement.",
                    title, MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES) return 0;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::wstring message = SUCCEEDED(hr) ? checkFrame() : L"Initialisation vidéo impossible.";
    if (SUCCEEDED(hr)) CoUninitialize();
    MessageBoxW(nullptr, message.c_str(), title, MB_OK | MB_ICONINFORMATION);
    return 0;
}
} // namespace tv::weremote
