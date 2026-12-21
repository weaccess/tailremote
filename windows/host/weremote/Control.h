#pragma once
#include <atomic>
#include <string>

namespace tv::weremote {
// Called only by the foreground dialog after an explicit local approval.
void runControl(const std::wstring& requestId, std::atomic_bool& stop);
}
