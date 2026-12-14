#pragma once

#include <chrono>
#include <map>
#include <string>
#include <utility>

namespace tvbox {

// One Spider, one detail response. IDs are retained only as digests.
class SameFilePreview {
public:
    using Clock = std::chrono::steady_clock;
    void observe(const std::string& detail, Clock::time_point now = Clock::now());
    std::string lookup(const std::string& flag, const std::string& id, Clock::time_point now = Clock::now()) const;
    static const char* reason(const std::string& text, const std::string& error);
    static std::string annotate(const std::string& text, const char* reason);
private:
    std::map<std::pair<std::string, std::string>, std::string> pairs_;
    Clock::time_point expires_{};
};

} // namespace tvbox
