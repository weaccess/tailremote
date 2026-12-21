#pragma once
#include "../media/CaptureFit.h"
#include <sstream>
#include <string>

namespace tv::weremote {
struct VideoProfile {
    // Backward compatible with the original 1080p pilot.
    int bitrate = 4000000;
    int width = 1920;
    int height = 1080;
    int hevcLevel = 0;
};

// Remove the optional session attribute before giving the offer to TailRTC.
// Auto follows TailRemote desktop's physical display bounds. Native leaves
// sizing to the capture source and the negotiated decoder limits.
inline VideoProfile takeVideoProfile(std::string& offer) {
    constexpr std::string_view tag = "a=x-weremote-video:";
    auto start = offer.find("\r\na=x-weremote-video:");
    if (start == std::string::npos || start >= offer.find("\r\nm=")) return {};
    start += 2;
    auto end = offer.find("\r\n", start);
    if (end == std::string::npos) return {};
    std::istringstream fields(offer.substr(start + tag.size(), end - start - tag.size()));
    offer.erase(start, end + 2 - start);
    std::string mode, extra;
    int width, height, level;
    if (!(fields >> mode >> width >> height >> level) || fields >> extra) return {};
    if (mode == "native") width = height = 0;
    else if (mode != "auto" || width < 320 || width > 16384 || height < 320 || height > 16384)
        return {};
    return {50000000, width, height, isValidHevcLevel(level) ? level : 0};
}
} // namespace tv::weremote
