#pragma once

#include <chrono>
#include <functional>
#include <set>
#include <utility>

#include "core/transport_trace.h"
#include "http/http_request.h"
#include "http/http_response.h"

namespace tvbox {

// Per Spider, retain only eligible (line, episode) pairs from the most recent detail.
// Signed media URLs and account state are never cached.
class PublicPlayback {
public:
    using Clock = std::chrono::steady_clock;
    using Fetch = std::function<HttpResponse(const HttpRequest&)>;
    void observe(const std::string& detail, Clock::time_point now = Clock::now());
    std::string resolve(const TransportTrace::Snapshot& failure, const std::string& flag,
                        const std::string& id, const Fetch& fetch = {},
                        Clock::time_point now = Clock::now()) const;
private:
    std::set<std::pair<std::string, std::string>> episodes_;
    Clock::time_point expires_{};
};

} // namespace tvbox
