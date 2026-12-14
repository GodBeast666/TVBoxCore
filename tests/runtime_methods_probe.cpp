#include <cstring>
#include <iostream>
#include <string>
#include "tvbox_core.h"

static bool checkPreview(void* engine) {
    const auto play = [&](const char* id) {
        const auto* text = tvbox_player_content_ex(engine, "fixture", "夸克原畫#01", id, "one,two");
        return text ? std::string(text) : std::string{};
    };
    const auto blank = play("a");
    if (blank.empty() || !tvbox_detail_content(engine, "fixture", "item") || play("a") != blank) return false;
    // A rejected preview has no data object. The guest catches JSONException
    // and can still return an independently obtained original address.
    if (play("missing-data") != R"({"url":"https://example.invalid/original","parse":0,"jx":0})") return false;
    const auto* preview = tvbox_player_content_ex(engine, "fixture", "夸克普画#01", "missing-data", "one,two");
    if (!preview || preview != blank) return false;
    if (tvbox_set_option(engine, "same_file_preview", "1") || play("a") != blank ||
        !tvbox_detail_content(engine, "fixture", "item")) return false;
    for (const auto* id : {"a", "b"}) {
        const auto result = play(id);
        if (result.find("same_file_preview") == std::string::npos ||
            result.find(*id == 'a' ? "empty_url" : "UnsatisfiedLinkError") == std::string::npos ||
            result.find("Referer") == std::string::npos) return false;
    }
    // Reject renamed, duplicate and other-share episodes and unknown IDs.
    for (const auto* id : {"c", "d", "e", "unknown"}) if (play(id) != blank) return false;
    // With no VIP flags the fixture's second call also fails. Preserve the first failure.
    if (tvbox_player_content_ex(engine, "fixture", "夸克原畫#01", "b", "")) return false;
    const auto* error = tvbox_last_error(engine);
    if (!error || !std::strstr(error, "UnsatisfiedLinkError")) return false;
    const auto* empty = tvbox_player_content_ex(engine, "fixture", "夸克原畫#01", "a", "");
    if (!empty || blank != empty) return false;
    return tvbox_set_option(engine, "same_file_preview", "0") == 0 && play("a") == blank;
}

// Standalone host. Only the published C ABI is available to this executable.
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    auto* engine = tvbox_create();
    if (!engine) return 2;
    const auto loaded = tvbox_load_source(engine, "fixture", "RuntimeMethods", argv[1], "");
    const auto* result = loaded == 0 ? tvbox_home_content(engine, "fixture", 1) : nullptr;
    const bool ok = result && std::strcmp(result, "ok") == 0;
    std::cout << "runtime methods " << (result ? result : tvbox_last_error(engine)) << std::endl;
    const bool preview = ok && checkPreview(engine);
    std::cout << "preview " << preview << std::endl;
    tvbox_destroy(engine);
    return preview ? 0 : 1;
}
