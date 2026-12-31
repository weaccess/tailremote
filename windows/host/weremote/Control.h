#pragma once
#include <atomic>
#include <string>

namespace tv::weremote {
struct Permissions { bool audio = false, clipboard = false; unsigned long lockSession = 0; };

// Only the enrolled user can opt in, separately for each password grant.
Permissions passwordSharing(const std::wstring& authorizedGrant = {});
bool rememberPasswordSharing(bool audio, bool clipboard);

// A nonzero lockSession restricts this stream to the locked Windows console.
void runControl(const std::wstring& requestId, std::atomic_bool& stop, Permissions permissions);
}
