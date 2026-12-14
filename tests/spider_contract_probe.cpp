#include <iostream>
#include <cstring>
#include <string>

#include "json/json_builder.h"
#include "tvbox_core.h"

namespace {

struct DialogProbe {
    int submissions = 0;
    bool cancel = false;
};

int TVBOX_CALL handleDialog(void* user, const char* key, const char* spec, const char* feedback,
                           char* output, size_t capacity) {
    auto& state = *static_cast<DialogProbe*>(user);
    if (state.cancel) return 0;
    if (std::string(key) != "fixture" || std::string(spec).find("Fixture") == std::string::npos) return -1;
    if (state.submissions > 1 || (state.submissions == 0 && feedback) ||
        (state.submissions == 1 && (!feedback || std::string(feedback).find("try again") == std::string::npos))) {
        return -1;
    }
    const std::string action = state.submissions++ == 0
        ? R"({"button":"save","values":{"name":"again"}})"
        : R"({"button":"save","values":{"name":"saved"}})";
    if (capacity < action.size()) return -1;
    std::memcpy(output, action.data(), action.size());
    return static_cast<int>(action.size());
}

int testHostExtensions(const char* jar) {
    void* engine = tvbox_create();
    if (!engine) return 2;
    bool passed = true;
    const auto expect = [&](bool ok, const char* name) {
        std::cout << name << '\t' << (ok ? "PASS" : tvbox_last_error(engine)) << '\n';
        passed = passed && ok;
    };
    const auto textEquals = [](const char* actual, const std::string& expected) {
        return actual && actual == expected;
    };
    expect(tvbox_load_source(engine, "fixture", "HostExtensionSpider", jar, "") == 0, "load");
    expect(tvbox_manual_video_check(engine, "fixture") == 1, "manualVideoCheck");
    expect(tvbox_is_video_format(engine, "fixture", "media.m3u8") == 1, "isVideoFormat true");
    expect(tvbox_is_video_format(engine, "fixture", "page.html") == 0, "isVideoFormat false");
    expect(tvbox_is_video_format(engine, "fixture", "fail") == -1 &&
           std::string(tvbox_last_error(engine)).find("fixture video check") != std::string::npos,
           "isVideoFormat exception");
    expect(textEquals(tvbox_action(engine, "fixture", "open"), "open"), "action and shared SpiderApi");
    expect(textEquals(tvbox_action(engine, "fixture", "loader"), "true"), "ClassLoader resolves host Spider");
    expect(textEquals(tvbox_action(engine, "fixture", "dns"), "127.0.0.1:4:16"), "safeDns IPv4 and IPv6");
    expect(textEquals(tvbox_action(engine, "fixture", "dnsError"), "unknown"), "safeDns failure");
    expect(textEquals(tvbox_action(engine, "fixture", "dnsMapping"), "127.0.0.2/127.0.0.1/16/127.0.0.1"),
           "OkDns exact, suffix, wildcard, and clear");
    expect(textEquals(tvbox_action(engine, "fixture", nullptr), ""), "action null result");
    expect(tvbox_action(engine, "fixture", "fail") == nullptr &&
           std::string(tvbox_last_error(engine)).find("fixture action") != std::string::npos,
           "action exception");
    expect(tvbox_action(engine, "fixture", "dialog") == nullptr &&
           std::string(tvbox_last_error(engine)).find("dialog host is unavailable") != std::string::npos,
           "dialog requires a host callback");
    DialogProbe dialog;
    expect(tvbox_set_dialog_handler(engine, handleDialog, &dialog) == 0, "register dialog host");
    expect(textEquals(tvbox_action(engine, "fixture", "dialog"), "saved") && dialog.submissions == 2,
           "dialog validation and retry");
    dialog.cancel = true;
    expect(textEquals(tvbox_action(engine, "fixture", "dismiss"), "dismissed"), "dialog cancellation");
    expect(tvbox_set_dialog_handler(engine, nullptr, nullptr) == 0, "unregister dialog host");
    expect(textEquals(tvbox_player_content(engine, "fixture", "test", "a&b /c"),
                      R"({"url":"http://127.0.0.1:9978/proxy?__tvbox_spider_proxy=1&episode=a%26b%20%2Fc"})"),
           "inherited proxyUrl");
    tvbox_proxy_response response{};
    const int result = tvbox_playback_proxy(engine, "fixture",
        R"({"__tvbox_spider_proxy":"1","episode":"a&b /c"})", &response);
    expect(result == 0 && response.status_code == 200 && response.body &&
           std::string(reinterpret_cast<const char*>(response.body), response.body_size) == "a&b /c",
           "playback dispatch to Spider.proxy");
    tvbox_destroy(engine);
    return passed ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--host-extensions") {
        return testHostExtensions(argv[2]);
    }
    if (argc >= 2 && std::string(argv[1]) == "--source") {
        if (argc != 7 && argc != 8) return 2;
        void* engine = tvbox_create();
        if (engine == nullptr) return 2;

        tvbox::JsonBuilder config;
        config.beginObject().key("spider").value(std::string(argv[2]));
        config.key("sites").beginArray().beginObject();
        config.key("key").value(std::string(argv[3])).key("type").value(3);
        config.key("api").value(std::string(argv[4]));
        config.key("ext").value(std::string(argv[5]));
        config.endObject().endArray().endObject();

        bool success = true;
        if (tvbox_set_option(engine, "log_file", argv[6]) != 0 ||
            tvbox_set_option(engine, "log_level", "debug") != 0) {
            std::cerr << "failed to configure debug logging\n";
            success = false;
        }
        if (success && tvbox_load_config(engine, config.str().c_str()) != 0) {
            std::cerr << "load\t" << tvbox_last_error(engine) << '\n';
            success = false;
        }
        if (success) {
            const char* home = tvbox_home_content(engine, argv[3], 1);
            if (home == nullptr) {
                std::cerr << "homeContent\t" << tvbox_last_error(engine) << '\n';
                success = false;
            } else {
                std::cout << "homeContent\t" << home << '\n';
            }
        }
        if (success && argc == 8) {
            const char* category = tvbox_category_content(engine, argv[3], argv[7], "1", 1, "{}");
            if (category == nullptr) {
                std::cerr << "categoryContent\t" << tvbox_last_error(engine) << '\n';
                success = false;
            } else {
                std::cout << "categoryContent\t" << category << '\n';
            }
        }
        tvbox_destroy(engine);
        return success ? 0 : 1;
    }

    if (argc < 2 || argc > 5) return 2;
    void* engine = tvbox_create();
    if (engine == nullptr) return 2;

    const auto load = [&](const char* ext) {
        return tvbox_load_source(engine, "fixture", "ContractSpider", argv[1], ext);
    };
    const auto load_config = [&](const char* key, const char* api, const char* ext) {
        tvbox::JsonBuilder config;
        config.beginObject().key("spider").value(std::string(argv[1]));
        config.key("sites").beginArray().beginObject();
        config.key("key").value(std::string(key)).key("type").value(3);
        config.key("api").value(std::string(api));
        config.key("ext").value(std::string(ext));
        config.endObject().endArray().endObject();
        return tvbox_load_config(engine, config.str().c_str());
    };
    const int load_result = argc >= 3 ? load_config("fixture", "csp_Bili", argv[2]) : load("config");
    if (load_result != 0) {
        std::cerr << tvbox_last_error(engine) << '\n';
        tvbox_destroy(engine);
        return 1;
    }

    bool success = true;
    const auto print = [&](const char* method, const char* result, const char* expected = nullptr) {
        if (result == nullptr) {
            std::cerr << method << '\t' << tvbox_last_error(engine) << '\n';
            success = false;
            return;
        }
        std::cout << method << '\t' << result << '\n';
        if (expected != nullptr && std::string(result) != expected) {
            std::cerr << method << " returned unexpected output\n";
            success = false;
        }
    };
    if (argc >= 3) {
        print("homeContent", tvbox_home_content(engine, "fixture", 1));
        if (argc >= 4) {
            print("detailContent", tvbox_detail_content(engine, "fixture", argv[3]));
        }
        if (argc == 5) {
            print("playerContent", tvbox_player_content(engine, "fixture", u8"B\u7ad9", argv[4]));
        }
        tvbox_destroy(engine);
        return success ? 0 : 1;
    }
    // initApi reflects the engine's declared loopback relay. Without declaring
    // one the probe legitimately reports an empty host/port, so declare the
    // same values the fixture expects (this only affects the self-test path;
    // the argc>=3 real-source branch already returned above).
    tvbox_set_option(engine, "local_proxy_host", "127.0.0.1");
    tvbox_set_option(engine, "local_proxy_port", "9978");
    tvbox_set_option(engine, "local_proxy_probe_port", "9978");

    print("homeContent", tvbox_home_content(engine, "fixture", 1),
          R"({"first":"config","second":"true"})");
    print("homeVideoContent", tvbox_home_video_content(engine, "fixture"),
          R"({"list":[{"vod_id":"config","vod_name":"Fixture"}]})");
    if (load_config("second", "csp_ContractSpider", "configOther") != 0) {
        std::cerr << "second init\t" << tvbox_last_error(engine) << '\n';
        success = false;
    } else {
        constexpr auto keys = R"(["second","missing","fixture","second"])";
        constexpr auto expected =
            R"([{"key":"second","data":"{\"first\":\"configOther\",\"second\":\"false\"}","error":null},)"
            u8R"({"key":"missing","data":null,"error":"源不存在：missing"},)"
            R"({"key":"fixture","data":"{\"first\":\"config\",\"second\":\"false\"}","error":null}])";
        for (int workers : {1, 20}) {
            if (tvbox_set_search_concurrency(engine, workers) != 0 ||
                tvbox_get_search_concurrency(engine) != workers) {
                std::cerr << "failed to set batch concurrency to " << workers << '\n';
                success = false;
            }
            print("homeBatch", tvbox_home_batch(engine, keys, 0), expected);
        }
        print("searchBatch", tvbox_search_batch(engine, R"(["second","fixture"])", "Blender", 0, "3"),
              R"([{"key":"second","data":"{\"first\":\"Blender\",\"second\":\"3\"}","error":null},)"
              R"({"key":"fixture","data":"{\"first\":\"Blender\",\"second\":\"3\"}","error":null}])");
    }
    const auto print_text = [&](const char* method, const char* result, const char* expected) {
        if (result == nullptr) {
            print(method, result);
            return;
        }
        tvbox::JsonBuilder encoded;
        encoded.value(result);
        std::cout << method << '\t' << encoded.str() << '\n';
        if (std::string(result) != expected || tvbox_last_error(engine)[0] != '\0') {
            std::cerr << method << " returned unexpected text or left a stale error\n";
            success = false;
        }
    };
    const auto expect_failure = [&](const char* method, const char* result, const char* expected) {
        const std::string error = tvbox_last_error(engine);
        std::cout << method << '\t' << error << '\n';
        if (result != nullptr || error.find(expected) == std::string::npos) {
            std::cerr << method << " did not return the expected error\n";
            success = false;
        }
    };
    constexpr auto live_url = "http://fixture.invalid/list.m3u?channel=a%2Fb&quality=hd";
    const std::string playlist = std::string("#EXTM3U\r\n#EXTINF:-1,Fixture\r\n") + live_url + "\r\n";
    print_text("liveContent", tvbox_live_content(engine, "fixture", live_url), playlist.c_str());
    expect_failure("liveContentError", tvbox_live_content(engine, "fixture", "fail"),
                   "Ljava/lang/IllegalStateException;: fixture live failure");
    print_text("liveContentEmpty", tvbox_live_content(engine, "fixture", nullptr), "");
    print_text("liveContentNull", tvbox_live_content(engine, "fixture", "null"), "");
    print_text("messageDigest", tvbox_live_content(engine, "fixture", "digest"), "32:71:35:71:35");
    print_text("fileReaders", tvbox_live_content(engine, "fixture",
               "file:tests/fixtures/reader_fixture.txt"), "alpha|beta|true");
    print_text("namedThreads", tvbox_live_content(engine, "fixture", "namedThreads"), "3");
    print_text("calendarAndLogger", tvbox_live_content(engine, "fixture", "calendarLogger"),
               "2020:0:2:3:4:5:321:fixture:true");
    print_text("collectionRetainAll", tvbox_live_content(engine, "fixture", "retainAll"),
               "true:2:b:c");
    print_text("hashSet", tvbox_live_content(engine, "fixture", "hashSet"), "true:true:2:false:true:true");
    print_text("requestValueTypes", tvbox_live_content(engine, "fixture", "requestValueTypes"),
               "ff:377:ffffffff:ffffffffffffffff:1:film:false:0:absent:4:0:[\"tv\",\"film\"]:true:true");
    print_text("gzipOutputStream", tvbox_live_content(engine, "fixture", "gzip"), "24:31:-117:-68:54");
    print_text("aesAndRandom", tvbox_live_content(engine, "fixture", "aes"), "16:28:-1:3:7:true");
    print_text("jsonAndDigit", tvbox_live_content(engine, "fixture", "jsonDigit"), "73:ok:73:true:15:7:15:-1");
    print_text("jsonPrefix", tvbox_live_content(engine, "fixture", "jsonPrefix"), "73:1:true");
    print_text("typedChar", tvbox_live_content(engine, "fixture", "typedChar"), "3:55357:56898:73:19:1");
    print_text("stringRegex", tvbox_live_content(engine, "fixture", "regex"),
               "123:true:false:a[1]b2:abc:$aa2");
    print_text("collectionsSort", tvbox_live_content(engine, "fixture", "sort"),
               "a-first:a-second:later");
    print_text("executor", tvbox_live_content(engine, "fixture", "executor"),
               "true:true:true:true:true:2:3");
    constexpr auto api_output =
        "config:1|http://127.0.0.1:9978|http://127.0.0.1:9978|9978|0|"
        "proxy://go=SuperParse&flag=prefix:&url=aHR0cHM6Ly9maXh0dXJlLmludmFsaWQvYT94PSsvPw|"
        "proxy://go=SuperParse&flag=&url=Pw|proxy://go=SuperParse&flag=&url=fn5-Pz8_|";
    print_text("initApi", tvbox_live_content(engine, "fixture", "api"), api_output);
    print_text("initApiRepeated", tvbox_live_content(engine, "fixture", "api"), api_output);
    print("categoryContent", tvbox_category_content(engine, "fixture", "animation", "2", 1,
                                                   R"({"year":"2026"})"),
          R"({"first":"animation","second":"2:2026"})");
    print("categoryContentExtendTypes", tvbox_category_content(
              engine, "fixture", "extendContract", "1", 1,
              R"(  {"scalar":"keep","enabled":true,"items":[1,"two",{"nested":false}],"object":{"k":"v"},"nothing":null}  )"),
          R"(extendContract|keep:true:[1,"two",{"nested":false}]:{"k":"v"}:missing)");
    print("detailContent", tvbox_detail_content(engine, "fixture", "one,two"),
          R"({"first":"one","second":"two"})");
    print("detailContentSpacedIds", tvbox_detail_content(engine, "fixture", " one , two ,"),
          R"({"first":" one ","second":" two "})");
    print("detailContentInteriorEmpty", tvbox_detail_content(engine, "fixture", "one,,two"),
          R"({"first":"one","second":""})");
    print("searchContent", tvbox_search_content(engine, "fixture", "Blender", 0),
          R"({"first":"Blender","second":"1"})");
    print("searchContentPage", tvbox_search_content_ex(engine, "fixture", "Blender", 0, "3"),
          R"({"first":"Blender","second":"3"})");
    print("searchContentEmptyPage", tvbox_search_content_ex(engine, "fixture", "Blender", 0, ""),
          R"({"first":"Blender","second":""})");
    print("searchContentQuick", tvbox_search_content_ex(engine, "fixture", "Blender", 1, "3"),
          R"({"first":"Blender","second":"3:quick"})");
    print("playerContent", tvbox_player_content(engine, "fixture", "bilibili", "sample"),
          R"({"first":"bilibili","second":"sample:0"})");
    print("playerContentVip", tvbox_player_content_ex(engine, "fixture", "bilibili", "sample",
                                                     " , hd\x1f,\t4k , , hd, "),
          R"({"first":"bilibili","second":"sample:3:hd:4k:hd"})");
    print("playerContentEmptyVip", tvbox_player_content_ex(engine, "fixture", "bilibili", "sample",
                                                          " ,\t, "),
          R"({"first":"bilibili","second":"sample:0"})");

    if (load("fail") == 0) {
        std::cerr << "init failure was reported as success\n";
        success = false;
    } else {
        const std::string error = tvbox_last_error(engine);
        std::cout << "initError\t" << error << '\n';
        if (error.find("IllegalStateException") == std::string::npos ||
            error.find("fixture init failure") == std::string::npos) success = false;
    }

    if (load("configApiFail") != 0) {
        std::cerr << "optional initApi hook prevented loading: " << tvbox_last_error(engine) << '\n';
        success = false;
    } else {
        print("homeAfterInitApiError", tvbox_home_content(engine, "fixture", 1),
              R"({"first":"configApiFail","second":"true"})");
    }

    if (load_config("legacy", "csp_LegacySearchSpider", "config") != 0) {
        std::cerr << "legacy init\t" << tvbox_last_error(engine) << '\n';
        success = false;
    } else {
        print("searchContentLegacy", tvbox_search_content_ex(engine, "legacy", "Blender", 0, "3"),
              R"({"first":"Blender","second":"legacy:false"})");
        expect_failure("liveContentMissing", tvbox_live_content(engine, "legacy", nullptr),
                       "liveContent(Ljava/lang/String;)Ljava/lang/String;");
        expect_failure("homeVideoContentMissing", tvbox_home_video_content(engine, "legacy"),
                       "homeVideoContent()Ljava/lang/String;");
    }
    tvbox_destroy(engine);
    return success ? 0 : 1;
}
