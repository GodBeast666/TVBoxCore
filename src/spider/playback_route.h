#pragma once

#include <chrono>
#include <functional>
#include <string>
#include "http/http_request.h"
#include "http/http_response.h"

namespace tvbox {
class JsonValue;
struct ProxyResponse;

class MediaRange {
public:
    using Fetch = std::function<HttpResponse(const HttpRequest&)>;
    void prepare(JsonValue& player, int port, const Fetch& fetch = {});
    void retireIfReplaced(const std::string& result);
    bool read(const JsonValue& params, ProxyResponse& out, std::string& error, const Fetch& fetch = {}) const;
private:
    HttpRequest source_;
    std::string id_;
    std::string etag_;
    uint64_t length_ = 0;
    std::chrono::steady_clock::time_point expires_{};
};
// One synchronous playerContent call. Never retain signed URLs in a global
// lookup table or change the values seen by guest JNI/DEX code.
class PlaybackRoute {
public:
    PlaybackRoute() : previous_(active_) { active_ = this; }
    ~PlaybackRoute() { active_ = previous_; }
    PlaybackRoute(const PlaybackRoute&) = delete;
    PlaybackRoute& operator=(const PlaybackRoute&) = delete;

    static void observe(const std::string& input, const std::string& output);
    bool resolve(std::string& result, MediaRange* media = nullptr, int port = 0) const;

private:
    static thread_local PlaybackRoute* active_;
    PlaybackRoute* previous_;
    std::string media_, proxy_;
    bool ambiguous_ = false;
};
} // namespace tvbox
