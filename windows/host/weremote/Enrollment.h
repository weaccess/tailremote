#pragma once
#include <string>

namespace tv::weremote {
enum class Action { Enroll, Available, Stop, Share, Approve, Decline, Password };
struct Result {
    unsigned long status{};
    std::wstring organization;
    std::wstring request;
    std::wstring state;
    std::wstring grant;
    bool control = false;
    std::wstring code, technician;
};
Result guestRequest(const std::string& server, const std::wstring& organization,
                    const Result& session, bool cancel = false);
std::wstring controller();
bool hasPassword();
bool profileUsesLock();
bool forgetProfile();
bool resumeAvailability();
void rememberAvailability(bool enabled);
Result enroll(const std::string& address, const std::string& code);
Result respond(Action action, const std::wstring& request = {}, const std::wstring& pin = {});
}
