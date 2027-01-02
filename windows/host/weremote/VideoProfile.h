#pragma once
#include "../media/CaptureFit.h"
#include <sstream>
#include <string>

namespace tv::weremote {
struct VideoProfile {
    // Keep the negotiated bounds even when starting in native or low-bandwidth
    // mode. Live commands may only select a preset, never set arbitrary limits.
    PixelSize automatic{1920, 1080};
    int hevcLevel = 0;
    std::string mode = "eco";

    bool select(std::string_view value) {
        if (value != "auto" && value != "native" && value != "eco") return false;
        mode = value;
        return true;
    }
    int bitrate() const { return mode == "eco" ? 4000000 : 50000000; }
    PixelSize bounds() const {
        if (mode == "native") return {0, 0};
        if (mode == "auto") return automatic;
        return {1920, 1080};
    }
};

// Remove the optional session attribute before giving the offer to TailRTC.
// Older viewers omit the attribute for the original 1080p pilot.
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
    VideoProfile profile;
    if (width < 320 || width > 16384 || height < 320 || height > 16384 || !profile.select(mode)) return {};
    profile.automatic = {width, height};
    profile.hevcLevel = isValidHevcLevel(level) ? level : 0;
    return profile;
}
} // namespace tv::weremote
