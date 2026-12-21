#pragma once
#include "transfer/Transfer.h"
#include <atomic>
#include <string_view>

namespace tv::weremote {
inline constexpr size_t maxText = 16384;

// Called only by the session worker after checking the local permission.
// A keyboard copy must never return the previous contents if nothing was selected.
inline std::string transferText(Transfer& clipboard, std::string_view command, DWORD before,
                                const std::atomic_bool& stop) {
    const bool copy = command == "wr:copy";
    if (copy || command == "wr:read") {
        if (copy) {
            const auto deadline = GetTickCount64() + 1200;
            while (!stop && GetClipboardSequenceNumber() == before) {
                if (GetTickCount64() >= deadline) return "wr:error:copy";
                Sleep(15);
            }
        }
        if (stop) return {};
        auto text = clipboard.clipboardText();
        if (text.empty() || text.size() > maxText)
            return copy ? "wr:error:copy" : "wr:error:read";
        return (copy ? "wr:copied:" : "wr:text:") + text;
    }
    constexpr std::string_view prefix = "wr:write:";
    if (!command.starts_with(prefix) || stop) return {};
    auto value = command.substr(prefix.size());
    const bool ok = !value.empty() && value.size() <= maxText && value.find('\0') == value.npos &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), nullptr, 0) > 0 &&
        clipboard.setClipboardText(std::string(value));
    return ok ? "wr:written" : "wr:error:write";
}
} // namespace tv::weremote
