#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace tvbox {
class HttpRequest;

struct CloudCookie {
    std::string name, value, domain, path;
    double expires = -1;
};
using CloudCookies = std::shared_ptr<const std::vector<CloudCookie>>;
CloudCookies parseCloudCookies(const std::string& json);
std::string cloudCookieHeader(const CloudCookies& cookies, const std::string& host,
                              const std::string& path, const std::string& existing);
// Full Cookie header, or empty when no scoped cookie can be added.
std::string mergeCloudCookies(const CloudCookies& cookies, const std::string& host,
                              const std::string& path, const std::string& existing);
bool normalizeCloudDirectory(HttpRequest& request, const CloudCookies& cookies);

class CloudCookieScope {
public:
    explicit CloudCookieScope(CloudCookies cookies) : previous_(active_) { active_ = std::move(cookies); }
    ~CloudCookieScope() { active_ = std::move(previous_); }
    CloudCookieScope(const CloudCookieScope&) = delete;
    CloudCookieScope& operator=(const CloudCookieScope&) = delete;
    static void clearCurrent() { active_.reset(); }
    static CloudCookies current() { return active_; }
private:
    static thread_local CloudCookies active_;
    CloudCookies previous_;
};

} // namespace tvbox
