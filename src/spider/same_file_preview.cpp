#include "spider/same_file_preview.h"

#include <tuple>
#include <vector>
#include "json/json_builder.h"
#include "utils/crypto_utils.h"
#include "utils/string_utils.h"

namespace tvbox {
namespace {
// Only '#name$' starts another episode. Preserve fragments in opaque IDs.
size_t episodeEnd(const std::string& group, size_t start) {
    for (auto pos = group.find('#', start); pos != group.npos; pos = group.find('#', pos + 1)) {
        const auto end = group.find_first_of("#$/:?", pos + 1);
        if (end == group.npos) break;
        if (group[end] != '$' || end == pos + 1) continue;
        size_t length = 0;
        for (size_t i = pos + 1; i < end; ++i) {
            if ((group[i] & 0xc0) != 0x80) ++length;
        }
        if (length <= 160) return pos;
    }
    return group.size();
}

// Match quality labels only. Two numbered shares on the same service are distinct.
std::string shareKey(const std::string& flag, bool& original) {
    if (flag.size() > 64) return {};
    auto line = str::toLower(flag);
    const auto hash = line.find('#');
    const auto suffix = hash == line.npos ? "" : line.substr(hash);
    if (!suffix.empty() && (suffix.size() < 2 || suffix.size() > 3 || suffix == "#0" || suffix == "#00" ||
                           suffix.find_first_not_of("0123456789", 1) != suffix.npos)) return {};
    line = str::replaceAll(line.substr(0, hash), "畫", "画");
    original = str::endsWith(line, "原画");
    if (!original && !str::endsWith(line, "普画")) return {};
    const auto provider = line.substr(0, line.size() - std::string("原画").size());
    if (provider != "夸克" && provider != "uc" && provider != "摆渡") return {};
    return provider + suffix;
}
} // namespace

void SameFilePreview::observe(const std::string& detail, Clock::time_point now) {
    pairs_.clear();
    expires_ = now + std::chrono::minutes(15);
    JsonValue doc;
    if (detail.size() > 1024 * 1024 || detail.find("原") == detail.npos ||
        !JsonParser::parse(detail, doc) || doc.has("error") || !doc.get("list").isArray()) return;
    size_t count = 0;
    for (const auto& row : doc.get("list").items()) {
        const auto flags = str::split(row.get("vod_play_from").asString(), "$$$");
        const auto groups = str::split(row.get("vod_play_url").asString(), "$$$");
        if (flags.size() != groups.size() || flags.size() > 256) { pairs_.clear(); return; }
        using Key = std::tuple<std::string, std::string, std::string>;
        std::map<Key, std::string> previews;
        std::vector<std::pair<Key, std::string>> originals;
        for (size_t i = 0; i < flags.size(); ++i) {
            const auto flag = str::trim(flags[i]);
            bool original = false;
            const auto share = shareKey(flag, original);
            if (share.empty()) continue;
            const auto& group = groups[i];
            for (size_t start = 0; start < group.size();) {
                if (++count > 4096) { pairs_.clear(); return; }
                const auto end = episodeEnd(group, start);
                const auto entry = group.substr(start, end - start);
                start = end + 1;
                const auto split = entry.find('$');
                if (split == entry.npos) continue;
                const auto name = str::trim(entry.substr(0, split));
                const auto id = str::trim(entry.substr(split + 1));
                if (name.empty() || id.empty()) continue;
                const Key key{share, name, crypto::sha256Hex(id)};
                if (original) originals.emplace_back(key, flag);
                else {
                    auto [it, inserted] = previews.emplace(key, flag);
                    if (!inserted) it->second.clear();
                }
            }
        }
        for (const auto& [key, flag] : originals) {
            const auto found = previews.find(key);
            const auto lookup = std::make_pair(flag, std::get<2>(key));
            auto [it, inserted] = pairs_.emplace(lookup, found == previews.end() ? "" : found->second);
            if (!inserted) it->second.clear();
        }
    }
}

std::string SameFilePreview::lookup(const std::string& flag, const std::string& id, Clock::time_point now) const {
    if (now >= expires_ || pairs_.empty()) return {};
    const auto it = pairs_.find({flag, crypto::sha256Hex(id)});
    return it == pairs_.end() ? std::string{} : it->second;
}

const char* SameFilePreview::reason(const std::string& text, const std::string& error) {
    if (!error.empty()) return str::startsWith(error, "未捕获 Java 异常：Ljava/lang/UnsatisfiedLinkError;")
                                ? "UnsatisfiedLinkError" : nullptr;
    if (text.size() > 1024) return nullptr;
    const auto doc = JsonParser::parse(text);
    const auto& url = doc.get("url");
    return doc.size() == 3 && doc.has("url") && (url.isNull() || (url.isString() && url.asString().empty())) &&
           doc.get("parse").toStringValue() == "0" && doc.get("jx").toStringValue() == "0" ? "empty_url" : nullptr;
}

std::string SameFilePreview::annotate(const std::string& text, const char* reason) {
    auto doc = JsonParser::parse(text);
    if (!doc.isObject() || doc.has("error") || doc.has("errMsg") || doc.has("msg") || doc.has("message") ||
        doc.has("tvbox_resolver") || doc.has("tvbox_original_error")) return {};
    for (const auto* key : {"parse", "jx"}) {
        if (doc.has(key) && doc.get(key).toStringValue() != "0") return {};
    }
    for (const auto* key : {"code", "status", "statusCode"}) {
        if (!doc.has(key)) continue;
        const auto value = doc.get(key).toStringValue();
        if (value != "0" && value != "200") return {};
    }
    const auto url = doc.get("url").asString();
    if (!str::startsWith(url, "https://") && !str::startsWith(url, "http://")) return {};
    doc.set("tvbox_resolver", JsonValue::makeString("same_file_preview"));
    doc.set("tvbox_original_error", JsonValue::makeString(reason));
    return toJson(doc);
}
} // namespace tvbox
