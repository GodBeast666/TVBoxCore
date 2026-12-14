#include "spider/playback_route.h"

#include <algorithm>
#include <charconv>
#include <random>
#include <string_view>
#include "http/http_client.h"
#include "http/cloud_cookies.h"
#include "spider/spider_interface.h"
#include "json/json_builder.h"
#include "utils/crypto_utils.h"
#include "utils/string_utils.h"

namespace tvbox {
namespace {
// Keep the same media origin boundary as the authenticated range probe.
bool mediaOrigin(std::string_view url) {
    if (url.size() > 8192 || url.substr(0, 8) != "https://" ||
        std::any_of(url.begin(), url.end(), [](unsigned char c) {
            return c <= 32 || c == 127 || c == '\\' || c == '#';
        })) return false;
    const auto slash = url.find('/', 8);
    if (slash == url.npos || slash + 1 == url.size()) return false;
    auto host = url.substr(8, slash - 8);
    if (host.size() > 4 && host.substr(host.size() - 4) == ":443") host.remove_suffix(4);
    if (host == "drive.quark.cn") return true;
    const auto dot = host.find('.');
    return dot > 3 && dot <= 63 && host.substr(0, 3) == "dl-" && host.substr(dot) == ".drive.quark.cn" &&
           host[dot - 1] != '-' && host.substr(3, dot - 3).find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == host.npos;
}

bool wrapped(const std::string& input, const std::string& output) {
    constexpr std::string_view prefix = "http://127.0.0.1:";
    std::string_view url(output);
    if (url.size() > 512 || url.substr(0, prefix.size()) != prefix || !mediaOrigin(input)) return false;
    url.remove_prefix(prefix.size());
    const auto path = url.find('/');
    if (path == 0 || path > 5 || url.find_first_not_of("0123456789") != path) return false;
    const auto query = url.find('?');
    if (query == url.npos || url.find_first_of("#\\ \r\n\t") != url.npos) return false;
    url.remove_prefix(query + 1);
    // The wrapper stores its own header map under MD5(input). This is only a
    // correlation key. The full JNI return must match the final player URL.
    for (std::string_view field : {"do=mutThread&port=", "&thread=", "&chunkSize="}) {
        if (url.substr(0, field.size()) != field) return false;
        url.remove_prefix(field.size());
        const auto length = url.find_first_not_of("0123456789");
        if (!length || length > 10) return false;
        url.remove_prefix(length);
    }
    return url == "&url=" + crypto::md5Hex(input);
}
bool number(std::string_view text, uint64_t& value) {
    if (text.empty()) return false;
    const auto r = std::from_chars(text.data(), text.data() + text.size(), value);
    return r.ec == std::errc{} && r.ptr == text.data() + text.size();
}

bool mediaInterval(std::string_view range, uint64_t length, uint64_t& start, uint64_t& end) {
    constexpr uint64_t limit = 8 * 1024 * 1024;
    if (range.substr(0, 6) != "bytes=" || range.size() > 47 || !length) return false;
    range.remove_prefix(6);
    const auto dash = range.find('-');
    if (dash == range.npos) return false;
    if (!dash) {
        uint64_t count = 0;
        if (!number(range.substr(1), count) || !count || count > limit) return false;
        start = length - std::min(length, count);
        end = length - 1;
        return true;
    }
    if (!number(range.substr(0, dash), start) || start >= length) return false;
    // A single C API response is buffered. Return one window and let the
    // caller resume at the next byte reported by Content-Range.
    if (dash + 1 == range.size()) {
        end = start + std::min<uint64_t>(length - start, 256 * 1024) - 1;
        return true;
    }
    if (!number(range.substr(dash + 1), end) || start > end || end - start >= limit) return false;
    end = std::min(end, length - 1);
    return true;
}

HttpResponse getRange(HttpRequest request, uint64_t first, uint64_t last, const MediaRange::Fetch& fetch) {
    request.addHeader("Range", "bytes=" + std::to_string(first) + "-" + std::to_string(last))
           .setMaxResponseBytes(static_cast<size_t>(last - first + 1));
    if (fetch) return fetch(request);
    CloudCookieScope scoped(nullptr); // use only headers from this player response
    HttpClient client;
    client.setVerifySsl(true);
    return client.perform(request);
}

bool matches(const HttpResponse& res, uint64_t first, uint64_t last, uint64_t& total) {
    const auto& encoding = res.header("Content-Encoding");
    if (res.hasError() || res.statusCode() != 206 || res.body().size() != last - first + 1 ||
        (!encoding.empty() && encoding != "identity")) return false;
    const auto expected = "bytes " + std::to_string(first) + "-" + std::to_string(last) + "/";
    const std::string_view range(res.header("Content-Range"));
    return range.substr(0, expected.size()) == expected && number(range.substr(expected.size()), total) &&
           total > last && total <= INT64_MAX;
}
} // namespace

void MediaRange::prepare(JsonValue& player, int port, const Fetch& fetch) {
    *this = {};
    const auto url = player.get("url").asString();
    if (port <= 0 || port > 65535 || !mediaOrigin(url)) return;
    HttpRequest request(url);
    request.setVerifySsl(true).setFollowRedirects(false).setTimeoutMs(8000).addHeader("Accept-Encoding", "identity");
    request.disableDefaultAcceptEncoding();
    request.disableTransportCookies();
    const auto& rawHeaders = player.get("header");
    JsonValue decoded;
    if (rawHeaders.isString() && !JsonParser::parse(rawHeaders.asString(), decoded)) return;
    const auto& headers = rawHeaders.isString() ? decoded : rawHeaders;
    if (!headers.isObject()) return;
    for (const auto& field : headers.members()) {
        const auto key = str::toLower(field.first);
        if (key == "url" && field.second.isNull()) continue;
        const auto value = field.second.asString();
        if (!field.second.isString() || value.size() > 16384 || value.find_first_of("\r\n\0", 0, 3) != value.npos) return;
        if (key == "user-agent") request.setUserAgent(value);
        else if (key == "referer" || key == "cookie") request.addHeader(field.first, value);
        else return;
    }
    const auto response = getRange(request, 0, 511, fetch);
    uint64_t total = 0;
    if (!matches(response, 0, 511, total)) return;
    const auto& data = response.body();
    // A PNG magic alone is not sufficient. Require a contiguous EBML header,
    // a Matroska DocType and a Segment at the exact declared header boundary.
    if (data.compare(0, 12, "\x89PNG\r\n\x1a\n\x1a\x45\xdf\xa3", 12) != 0) return;
    const unsigned size = static_cast<unsigned char>(data[12]);
    if (size < 0x80 || size >= 0xff) return;
    const size_t segment = 13 + (size & 0x7f);
    if (data.compare(segment, 4, "\x18\x53\x80\x67", 4) != 0 ||
        std::string_view(data).substr(13, segment - 13).find("\x42\x82\x88matroska") == std::string_view::npos) return;
    std::random_device random;
    std::string nonce(16, '\0');
    for (char& byte : nonce) byte = static_cast<char>(random());
    id_ = crypto::toHex(nonce);
    length_ = total - 8;
    // Bind subsequent windows to the representation used to identify the container.
    // Keep validators internal, since the proxy serves a different byte sequence.
    etag_ = response.header("ETag");
    source_ = std::move(request);
    expires_ = std::chrono::steady_clock::now() + std::chrono::hours(4);
    player.set("url", JsonValue::makeString("http://127.0.0.1:" + std::to_string(port) + "/proxy?do=__tvbox_media&id=" + id_));
    player.remove("header");
    player.set("format", JsonValue::makeString("mkv"));
    player.set("tvbox_resolver", JsonValue::makeString("mutThread_mkv"));
}

void MediaRange::retireIfReplaced(const std::string& result) {
    if (id_.empty()) return;
    if (std::chrono::steady_clock::now() >= expires_ || result.size() > 1024 * 1024) {
        *this = {};
        return;
    }
    // A failed quality probe can return a numeric error marker as its URL.
    // Replace a live stream only when there is a new absolute media address.
    const auto doc = JsonParser::parse(result);
    if (doc.has("error") || doc.has("errMsg")) return;
    const auto absolute = [](const JsonValue& value) {
        if (!value.isString()) return false;
        const auto& text = value.asString();
        const auto scheme = text.find("://");
        return scheme != text.npos && scheme > 0 && scheme + 3 < text.size();
    };
    const auto& url = doc.get("url");
    if (absolute(url) || (url.isArray() && std::any_of(url.items().begin(), url.items().end(), absolute))) *this = {};
}

bool MediaRange::read(const JsonValue& params, ProxyResponse& out, std::string& error, const Fetch& fetch) const {
    out = {};
    error.clear();
    if (id_.empty() || params.get("id").asString() != id_ || std::chrono::steady_clock::now() >= expires_) {
        error = "Inactive media route";
        return false;
    }
    uint64_t start = 0, end = 0;
    if (!mediaInterval(params.get("Range").asString(), length_, start, end)) {
        out.status_code = 416;
        out.headers.set("Content-Range", JsonValue::makeString("bytes */" + std::to_string(length_)));
        return true;
    }
    auto response = getRange(source_, start + 8, end + 8, fetch);
    uint64_t total = 0;
    if (!matches(response, start + 8, end + 8, total) || total != length_ + 8) {
        error = "Invalid upstream media range (HTTP " + std::to_string(response.statusCode()) + ")";
        return false;
    }
    if (!etag_.empty() && response.header("ETag") != etag_) {
        error = "Upstream media ETag changed or missing";
        return false;
    }
    out.status_code = 206;
    out.content_type = "video/x-matroska";
    out.headers.set("Accept-Ranges", JsonValue::makeString("bytes"));
    out.headers.set("Content-Range", JsonValue::makeString("bytes " + std::to_string(start) + "-" +
                    std::to_string(end) + "/" + std::to_string(length_)));
    out.body = std::move(response.body());
    return true;
}

thread_local PlaybackRoute* PlaybackRoute::active_ = nullptr;

void PlaybackRoute::observe(const std::string& input, const std::string& output) {
    auto* route = active_;
    if (!route || route->ambiguous_ || !wrapped(input, output)) return;
    if (!route->proxy_.empty() && (route->proxy_ != output || route->media_ != input)) {
        route->ambiguous_ = true;
        return;
    }
    route->media_ = input;
    route->proxy_ = output;
}

bool PlaybackRoute::resolve(std::string& result, MediaRange* media, int port) const {
    if (active_ != this || ambiguous_ || proxy_.empty() || result.size() > 1024 * 1024) return false;
    JsonValue doc;
    if (!JsonParser::parse(result, doc) || doc.get("url").asString() != proxy_ ||
        doc.get("parse").toStringValue() != "0" || doc.get("jx").toStringValue() != "0" ||
        doc.has("tvbox_resolver") || doc.has("error") || doc.has("errMsg") || doc.has("message") || doc.has("msg")) return false;
    for (const auto* key : {"code", "status", "statusCode"}) {
        if (!doc.has(key)) continue;
        auto value = doc.get(key).toStringValue();
        if (value != "0" && value != "200") return false;
    }
    doc.set("url", JsonValue::makeString(media_));
    doc.set("tvbox_resolver", JsonValue::makeString("mutThread"));
    if (media && port) media->prepare(doc, port);
    result = toJson(doc);
    return true;
}
} // namespace tvbox
