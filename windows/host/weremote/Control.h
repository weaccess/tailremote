#pragma once
#include <atomic>
#include <string>

namespace tv::weremote {
struct Permissions { bool audio = false, clipboard = false; unsigned long lockSession = 0; bool guest = false; };

void runGuest(const std::string& address, const std::wstring& id, const std::wstring& grant,
              std::atomic_bool& stop);

// A nonzero lockSession restricts this stream to the locked Windows console.
void runControl(const std::wstring& requestId, std::atomic_bool& stop, Permissions permissions);
}
