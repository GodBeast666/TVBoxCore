#pragma once

#include <charconv>
#include <cstdint>
#include <string_view>

#include "http/http_response.h"
#include "utils/crypto_utils.h"

namespace tvbox {

// Only restore range metadata when one upstream response matches the requested span
// and the proxy returns the same bytes. The scope is confined to one host invocation.
class ProxyContentRange {
public:
    explicit ProxyContentRange(std::string_view request)
        : previous_(active_) {
        active_ = nullptr;
        if (request.substr(0, 6) != "bytes=") return;
        const auto split = request.find('-', 6);
        if (split != std::string_view::npos && number(request.substr(6, split - 6), first_) &&
            number(request.substr(split + 1), last_) && first_ <= last_) {
            active_ = this;
        }
    }
    ~ProxyContentRange() { active_ = previous_; }
    ProxyContentRange(const ProxyContentRange&) = delete;
    ProxyContentRange& operator=(const ProxyContentRange&) = delete;

    static void observe(const HttpResponse& response) {
        if (active_ && response.statusCode() == 206 && !response.hasError()) active_->capture(response);
    }

    std::string match(const std::string& body) const {
        if (conflicting_ || header_.empty() || body.size() != size_ || crypto::sha256Hex(body) != digest_) return {};
        return header_;
    }

private:
    static bool number(std::string_view text, uint64_t& result) {
        if (text.empty()) return false;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
        return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
    }

    void capture(const HttpResponse& response) {
        const auto& encoding = response.header("Content-Encoding");
        if (!encoding.empty() && encoding != "identity") return;
        const auto& raw = response.header("Content-Range");
        const std::string_view range(raw);
        if (range.substr(0, 6) != "bytes ") return;
        const auto dash = range.find('-', 6);
        const auto slash = range.find('/', 6);
        uint64_t first = 0, last = 0, total = 0;
        if (dash == std::string_view::npos || slash == std::string_view::npos || dash >= slash ||
            !number(range.substr(6, dash - 6), first) ||
            !number(range.substr(dash + 1, slash - dash - 1), last) ||
            !number(range.substr(slash + 1), total) || first != first_ || first > last ||
            last >= total || last != (last_ < total ? last_ : total - 1) ||
            last - first + 1 != response.body().size()) return;
        const auto digest = crypto::sha256Hex(response.body());
        if (header_.empty()) {
            header_ = raw;
            size_ = response.body().size();
            digest_ = digest;
        } else if (raw != header_ || digest != digest_) {
            conflicting_ = true;
        }
    }

    inline static thread_local ProxyContentRange* active_ = nullptr;
    ProxyContentRange* previous_;
    uint64_t first_ = 0;
    uint64_t last_ = 0;
    bool conflicting_ = false;
    size_t size_ = 0;
    std::string header_;
    std::string digest_;
};

} // namespace tvbox
