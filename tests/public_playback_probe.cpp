#include "spider/public_playback.h"
#include "spider/playback_route.h"
#include "utils/crypto_utils.h"
#include "spider/spider_interface.h"
#include "json/json_builder.h"
#include <iostream>

using namespace tvbox;
#define CHECK(condition) do { if (!(condition)) { std::cerr << "failed line " << __LINE__ << '\n'; return 1; } } while (0)

int main() {
    const std::string media = "https://dl-test.drive.quark.cn/a.mp4?query=one%2Ftwo&name=x";
    const auto proxyFor = [](const std::string& input) {
        return "http://127.0.0.1:9975/proxy/?do=mutThread&port=9966&thread=8&chunkSize=256&url=" + crypto::md5Hex(input);
    };
    const auto player = [](const std::string& target) {
        return R"({"url":")" + target + R"(","header":{"Url":null,"Referer":"https://drive.quark.cn/"},"parse":0,"jx":"0","subs":[]})";
    };
    const auto proxy = proxyFor(media);
    {
        std::string data = "\x89PNG\r\n\x1a\n\x1a\x45\xdf\xa3\x8b\x42\x82\x88matroska\x18\x53\x80\x67";
        data.resize(1024, 'z');
        bool correct = true;
        std::string expected = "bytes=0-511";
        size_t reported = data.size();
        std::string etag;
        auto fetchRange = [&](const HttpRequest& req) {
            correct &= req.userAgent() == "test" && req.verifySsl() && !req.followRedirects() && !req.transportCookiesEnabled();
            std::string range;
            for (auto& h : req.headers()) if (h.first == "Range") range = h.second;
            correct &= range == expected;
            const auto start = std::stoul(expected.substr(6));
            HttpResponse r;
            r.setStatusCode(206);
            if (!etag.empty()) r.addHeader("ETag", etag);
            r.addHeader("Content-Range", "bytes " + expected.substr(6) + "/" + std::to_string(reported));
            r.setBody(data.substr(start, req.maxResponseBytes()));
            return r;
        };
        MediaRange mapping;
        auto headers = JsonParser::parse(R"({"User-Agent":"test","Cookie":"private","Url":null})");
        for (bool encoded : {true, false}) {
            auto doc = JsonParser::parse(player(media));
            doc.set("header", encoded ? JsonValue::makeString(toJson(headers)) : headers);
            expected = "bytes=0-511";
            mapping.prepare(doc, 5000, fetchRange);
            const auto url = doc.stringAt("url");
            CHECK(correct && url.find("http://127.0.0.1:5000/proxy?do=__tvbox_media&id=") == 0);
            CHECK(!doc.has("header") && toJson(doc).find("private") == std::string::npos);
            auto params = JsonValue::makeObject();
            params.set("id", JsonValue::makeString(url.substr(url.size() - 32)));
            ProxyResponse response;
            std::string error;
            params.set("Range", JsonValue::makeString("bytes=0-3"));
            expected = "bytes=8-11";
            CHECK(mapping.read(params, response, error, fetchRange) && correct);
            CHECK(response.status_code == 206 && response.body == data.substr(8, 4));
            CHECK(response.headers.stringAt("Content-Range") == "bytes 0-3/1016");
            mapping.retireIfReplaced(R"({"parse":0,"jx":0,"url":""})");
            mapping.retireIfReplaced(R"({"url":null})");
            mapping.retireIfReplaced(R"({"url":"1234567","jx":0,"parse":0})");
            mapping.retireIfReplaced(R"({"url":["HD",""]})");
            mapping.retireIfReplaced(R"({"error":"failed","url":"https://example.invalid/error"})");
            mapping.retireIfReplaced("");
            params.set("Range", JsonValue::makeString("bytes=1000-"));
            expected = "bytes=1008-1023";
            CHECK(mapping.read(params, response, error, fetchRange) && correct && response.body.size() == 16);
            CHECK(response.headers.stringAt("Content-Range") == "bytes 1000-1015/1016");
            params.set("Range", JsonValue::makeString("bytes=-5"));
            expected = "bytes=1019-1023";
            CHECK(mapping.read(params, response, error, fetchRange) && correct && response.body.size() == 5);
            CHECK(response.headers.stringAt("Content-Range") == "bytes 1011-1015/1016");
            params.set("Range", JsonValue::makeString("bytes=1015-1024"));
            expected = "bytes=1023-1023";
            CHECK(mapping.read(params, response, error, fetchRange) && correct && response.body == "z");
            reported = 1025;
            CHECK(!mapping.read(params, response, error, fetchRange));
            reported = 1024;
            for (auto invalid : {"bytes=1016-1020", "bytes=0-8388608", "bytes=5-4", "bytes=1-2,3-4", "bytes=-0",
                                 "bytes=1016-", "bytes=-", "bytes=--4", "bytes=-8388609", "bytes=18446744073709551616-"}) {
                params.set("Range", JsonValue::makeString(invalid));
                CHECK(mapping.read(params, response, error, fetchRange) && response.status_code == 416);
                CHECK(response.body.empty() && error.empty() && response.headers.stringAt("Content-Range") == "bytes */1016");
            }
            mapping.retireIfReplaced(encoded ? player(media) : R"({"url":["HD","https://example.invalid/video"]})");
            CHECK(!mapping.read(params, response, error, fetchRange));
            auto direct = JsonParser::parse(player(media));
            direct.set("header", headers);
            expected = "bytes=0-511";
            data[8] = 'x';
            mapping.prepare(direct, 5000, fetchRange);
            CHECK(direct.stringAt("url") == media && !mapping.read(params, response, error, fetchRange));
            data[8] = '\x1a';
        }
        reported = 300008;
        data.resize(reported, 'z');
        auto doc = JsonParser::parse(player(media));
        doc.set("header", headers);
        mapping.prepare(doc, 5000, fetchRange);
        auto params = JsonValue::makeObject();
        const auto url = doc.stringAt("url");
        params.set("id", JsonValue::makeString(url.substr(url.size() - 32)));
        ProxyResponse response;
        std::string error;
        params.set("Range", JsonValue::makeString("bytes=0-"));
        expected = "bytes=8-262151";
        CHECK(mapping.read(params, response, error, fetchRange) && correct && response.body.size() == 262144);
        CHECK(response.headers.stringAt("Content-Range") == "bytes 0-262143/300000");
        params.set("Range", JsonValue::makeString("bytes=262144-"));
        expected = "bytes=262152-300007";
        CHECK(mapping.read(params, response, error, fetchRange) && correct && response.body.size() == 37856);
        CHECK(response.headers.stringAt("Content-Range") == "bytes 262144-299999/300000");
        // Equal lengths alone cannot establish that two windows belong to the same file.
        doc = JsonParser::parse(player(media));
        doc.set("header", headers);
        expected = "bytes=0-511";
        etag = R"("first")";
        mapping.prepare(doc, 5000, fetchRange);
        const auto tagged = doc.stringAt("url");
        params.set("id", JsonValue::makeString(tagged.substr(tagged.size() - 32)));
        params.set("Range", JsonValue::makeString("bytes=-64"));
        expected = "bytes=299944-300007";
        CHECK(mapping.read(params, response, error, fetchRange) && correct && response.body.size() == 64);
        etag = R"("second")";
        CHECK(!mapping.read(params, response, error, fetchRange) && response.body.empty());
        etag.clear();
        CHECK(!mapping.read(params, response, error, fetchRange) && response.body.empty());
    }
    PlaybackRoute::observe(media, proxy);
    {
        PlaybackRoute call;
        auto reply = player(proxy);
        CHECK(!call.resolve(reply));
        PlaybackRoute::observe(media, proxy + "0");
        CHECK(!call.resolve(reply));
        PlaybackRoute::observe(media, proxy);
        PlaybackRoute::observe(media, proxy);
        {
            PlaybackRoute nested;
            CHECK(!nested.resolve(reply) && !call.resolve(reply));
        }
        auto other = player(proxy + "1");
        CHECK(!call.resolve(other));
        auto rejected = player(proxy);
        rejected.insert(1, R"("status":403,)");
        CHECK(!call.resolve(rejected));
        CHECK(call.resolve(reply));
        const auto parsed = JsonParser::parse(reply);
        CHECK(parsed.stringAt("url") == media && parsed.stringAt("tvbox_resolver") == "mutThread");
        CHECK(parsed.get("subs").isArray() && parsed.stringAt("header.Referer") == "https://drive.quark.cn/");
        CHECK(parsed.get("parse").isNumber() && parsed.get("jx").isString());
        PlaybackRoute::observe(media + "b", proxyFor(media + "b"));
        reply = player(proxy);
        CHECK(!call.resolve(reply));
    }
    for (std::string bad : {"http://drive.quark.cn/a", "https://drive.quark.cn.example.org/a",
                            "https://user@drive.quark.cn/a", "https://dl-x.drive.quark.cn:8080/a",
                            "https://dl-x.drive.quark.cn/a#b", "https://dl-x.drive.quark.cn/a\r\nb"}) {
        PlaybackRoute call;
        auto reply = player(proxyFor(bad));
        PlaybackRoute::observe(bad, proxyFor(bad));
        CHECK(!call.resolve(reply));
    }
    const std::string catalog = R"({"class":[{"type_id":1,"type_name":"test}"}]})";
    CHECK(normalizeCatalogJson(catalog) == catalog);
    JsonValue fixed;
    CHECK(JsonParser::parse(normalizeCatalogJson(catalog + "\r\n }\n"), fixed));
    CHECK(fixed.stringAt("tvbox_catalog_repair") == "extra_closing_brace");
    CHECK(fixed.stringAt("class.0.type_name") == "test}");
    for (auto suffix : {"{}", "}}", "x}", "/*comment*/}", "null"}) {
        CHECK(normalizeCatalogJson(catalog + suffix) == catalog + suffix);
    }
    const std::string invalid = R"({"class":[{}]}})";
    CHECK(normalizeCatalogJson(invalid) == invalid);
    using Clock = PublicPlayback::Clock;
    const auto now = Clock::now();
    SameFilePreview preview;
    preview.observe(R"({"list":[{"vod_play_from":"UC原画$$$UC普画","vod_play_url":"A$x#part#B$y$$$B$y#A$x#part"}]})", now);
    CHECK(preview.lookup("UC原画", "x", now).empty());
    CHECK(preview.lookup("UC原画", "x#part", now) == "UC普画");
    CHECK(preview.lookup("UC原画", "y", now) == "UC普画");
    CHECK(preview.lookup("UC原画", "y", now + std::chrono::minutes(15)).empty());
    preview.observe(R"({"list":[{"vod_play_from":"UC原画","vod_play_url":"A$x"},{"vod_play_from":"UC普画","vod_play_url":"A$x"}]})", now);
    CHECK(preview.lookup("UC原画", "x", now).empty());
    CHECK(preview.lookup("UC原画", "y", now).empty());
    for (auto extra : {R"("code":401)", R"("status":"403")", R"("statusCode":429)", R"("jx":1)",
                       R"("parse":"1")", R"("msg":"login required")"}) {
        CHECK(SameFilePreview::annotate(std::string(R"({"url":"https://example.invalid/",)") + extra + "}", "empty_url").empty());
    }
    PublicPlayback p, other;
    const auto detail = R"({"list":[{"vod_play_from":"B站$$$B站普画","vod_play_url":"A$12+34#B$0+12#C$1+2+3#D$1+2&x#E$12+BVabcdef1234#F$2+0001$$$G$56+78"}]})";
    p.observe(detail, now);
    TransportTrace trace;
    trace.recordFor("local", "timeout", true);
    auto snap = trace.snapshot();
    const std::string url = "https://cdn.bilivideo.com/example.mp4";
    HttpResponse response;
    response.setStatusCode(200);
    auto reply = [&](const std::string& target) {
        response.setBody(R"({"code":0,"data":{"durl":[{"url":")" + target + R"("}]}})");
    };
    reply(url);
    int calls = 0;
    bool valid = true;
    auto fetch = [&](const HttpRequest& r) {
        ++calls;
        valid &= r.verifySsl() && !r.followRedirects() && !r.transportCookiesEnabled() &&
            r.cookie().empty() && r.timeoutMs() <= 5000 && r.maxResponseBytes() == 262144 &&
            r.fullUrl().find("https://api.bilibili.com/x/player/playurl?avid=12&cid=34&") == 0;
        return response;
    };
    auto run = [&] { return p.resolve(snap, "B站", "12+34", fetch, now); };
    CHECK(other.resolve(snap, "B站", "12+34", fetch, now).empty());
    CHECK(p.resolve(snap, "B站", "12+34", fetch, now + std::chrono::hours(1)).empty());
    CHECK(p.resolve(snap, "B站普画", "12+34", fetch, now).empty());
    for (auto id : {"56+78","0+12","1+2+3","1+2&x","12+BVabcdef1234","2+0001","111+222"})
        CHECK(p.resolve(snap, "B站", id, fetch, now).empty());
    trace.recordRecovery("other");
    CHECK(p.resolve(trace.snapshot(), "B站", "12+34", fetch, now).empty());
    trace.reset();
    trace.recordFor("external", "timeout");
    CHECK(p.resolve(trace.snapshot(), "B站", "12+34", fetch, now).empty());
    CHECK(calls == 0);
    JsonValue doc;
    CHECK(JsonParser::parse(run(), doc) && calls == 1 && valid);
    CHECK(doc.stringAt("url") == url && doc.intAt("parse", -1) == 0 &&
          doc.stringAt("tvbox_resolver") == "bili_progressive" &&
          !doc.stringAt("header.User-Agent").empty() && !doc.stringAt("header.Referer").empty());
    response.setStatusCode(403);
    CHECK(run().empty() && calls == 2);
    response.setStatusCode(200);
    response.setBody(R"({"code":-101})");
    CHECK(run().empty() && calls == 3);
    response.setBody(R"({"code":0,"data":{"durl":[{},{}]}})");
    CHECK(run().empty());
    for (auto bad : {"https://cdn.bilivideo.com.invalid/x","https://x@cdn.bilivideo.com/x",
                     "http://cdn.bilivideo.com/x","https://cdn.bilivideo.com:123/x",
                     "https://x\\\\.bilivideo.com/x","https://cdn.bilivideo.com/\\nx"}) {
        reply(bad);
        CHECK(run().empty());
    }
    reply(url);
    p.observe("{}", now);
    CHECK(run().empty());
    p.observe(R"({"list":[{"vod_play_from":"B站$$$other","vod_play_url":"A$12+34"}]})", now);
    CHECK(run().empty());
    std::cout << "public playback checks passed\n";
}
