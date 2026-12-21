#pragma once
#include <string>

namespace tv::weremote {
enum class Action { Enroll, Available, Stop, Share, Approve, Decline };
struct Result {
    unsigned long status{};
    std::wstring organization;
    std::wstring request;
    std::wstring state;
    bool control = false;
};
std::wstring controller();
Result enroll(const std::string& address, const std::string& code);
Result respond(Action action, const std::wstring& request = {}, const std::wstring& pin = {});
}
