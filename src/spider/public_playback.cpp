#include "spider/public_playback.h"

#include <algorithm>
#include <string_view>

#include "http/cloud_cookies.h"
#include "http/http_client.h"
#include "json/json_builder.h"
#include "utils/string_utils.h"

namespace tvbox {
namespace {
constexpr auto referer = "https://www.bilibili.com/";
constexpr auto agent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/126.0.0.0 Safari/537.36";

bool positiveId(std::string_view s) {
    return !s.empty() && s.size() <= 20 && s.front() != '0' &&
           s.find_first_not_of("0123456789") == std::string_view::npos;
}

bool mediaUrl(const std::string& url) {
    if (url.size() > 16384 || !str::startsWith(url, "https://") ||
        std::any_of(url.begin(), url.end(), [](unsigned char c) {
            return c <= 32 || c >= 127 || c == '\\' || c == '#';
        })) return false;
    const auto end = url.find('/', 8);
    if (end == std::string::npos || end + 1 == url.size() || end > 261) return false;
    const auto host = str::toLower(url.substr(8, end - 8));
    if (host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") != std::string::npos)
        return false;
    for (const auto& label : str::split(host, ".")) {
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
    }
    return str::endsWith(host, ".bilivideo.com") || str::endsWith(host, ".bilivideo.cn") ||
           str::endsWith(host, ".bilibili.com");
}

HttpResponse anonymousGet(const HttpRequest& req) {
    CloudCookieScope scope(nullptr);
    TransportTrace::Binding isolate(std::make_shared<TransportTrace>());
    HttpClient client;
    client.setVerifySsl(true);
    return client.perform(req);
}
} // namespace

void PublicPlayback::observe(const std::string& detail, Clock::time_point now) {
    episodes_.clear();
    expires_ = now + std::chrono::minutes(15);
    JsonValue doc;
    if (detail.size() > 1024 * 1024 || detail.find("B站") == std::string::npos ||
        !JsonParser::parse(detail, doc) || doc.has("error") || !doc.get("list").isArray()) return;
    for (const auto& row : doc.get("list").items()) {
        const auto flags = str::split(row.get("vod_play_from").asString(), "$$$");
        const auto groups = str::split(row.get("vod_play_url").asString(), "$$$");
        if (flags.size() != groups.size()) continue;
        for (size_t i = 0; i < flags.size(); ++i) {
            if (flags[i] != "B站" && flags[i] != "B站普画") continue;
            for (const auto& ep : str::split(groups[i], "#")) {
                const auto pos = ep.find('$');
                if (pos == std::string::npos) continue;
                const auto id = std::string_view(ep).substr(pos + 1);
                const auto plus = id.find('+');
                if (plus != std::string::npos && positiveId(id.substr(0, plus)) && positiveId(id.substr(plus + 1)))
                    episodes_.emplace(flags[i], std::string(id));
                if (episodes_.size() >= 2048) return;
            }
        }
    }
}

std::string PublicPlayback::resolve(const TransportTrace::Snapshot& failure, const std::string& flag,
                                    const std::string& id, const Fetch& fetch, Clock::time_point now) const {
    if (!failure.loopback_connect_timeout || !failure.root_operation_linked ||
        failure.later_success || !failure.context.empty() || now >= expires_ ||
        !episodes_.count({flag, id})) return {};
    const auto plus = id.find('+');
    for (const auto quality : {"64", "32", "16"}) {
        HttpRequest req("https://api.bilibili.com/x/player/playurl");
        req.addParam("avid", id.substr(0, plus)).addParam("cid", id.substr(plus + 1))
           .addParam("qn", quality).addParam("fnval", "1").addParam("fnver", "0")
           .addParam("fourk", "0").addParam("platform", "html5")
           .setUserAgent(agent).addHeader("Referer", referer).addHeader("Accept-Encoding", "identity")
           .setTimeoutMs(5000).setVerifySsl(true).setFollowRedirects(false).setMaxResponseBytes(256 * 1024);
        req.disableDefaultAcceptEncoding();
        req.disableTransportCookies();
        const auto response = fetch ? fetch(req) : anonymousGet(req);
        JsonValue doc;
        if (response.hasError() || response.statusCode() != 200 || response.body().size() > req.maxResponseBytes() ||
            !JsonParser::parse(response.body(), doc) || !doc.get("code").isNumber() ||
            doc.get("code").asDouble() != 0) return {};
        const auto& segments = doc.get("data").get("durl");
        if (!segments.isArray() || segments.size() != 1) continue;
        const auto url = segments.at(0).get("url").asString();
        if (!mediaUrl(url)) return {};
        JsonBuilder out;
        return out.beginObject().key("parse").value(0).key("url").value(url)
            .key("header").beginObject().key("Referer").value(referer).key("User-Agent").value(agent).endObject()
            .key("tvbox_resolver").value("bili_progressive")
            .key("tvbox_original_error").value("loopback_connect_timeout").endObject().str();
    }
    return {};
}

} // namespace tvbox
