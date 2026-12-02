#include "spider/cms_source.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "json/json_builder.h"
#include "json/json_parser.h"
#include "spider/spider_loader.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const char* kTag = "cms";

// ----------------------------------------------------------------
// 极简 XML 读取（只服务苹果CMS 的固定结构，不做通用 XML）
// ----------------------------------------------------------------

struct XmlNode {
    std::string open_tag;   // "<ty id=\"1\">"
    std::string inner;      // "电影"
};

// 精确匹配标签名：<tag> <tag/> <tag attr=..>
size_t findOpenTag(const std::string& xml, const std::string& tag, size_t from) {
    const std::string needle = "<" + tag;
    size_t pos = from;
    while ((pos = xml.find(needle, pos)) != std::string::npos) {
        const size_t after = pos + needle.size();
        if (after >= xml.size()) return std::string::npos;
        const char c = xml[after];
        if (c == '>' || c == '/' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            return pos;
        }
        pos = after;
    }
    return std::string::npos;
}

std::vector<XmlNode> xmlNodes(const std::string& xml, const std::string& tag) {
    std::vector<XmlNode> out;
    size_t pos = 0;
    while (pos < xml.size()) {
        const size_t open = findOpenTag(xml, tag, pos);
        if (open == std::string::npos) break;

        const size_t gt = xml.find('>', open);
        if (gt == std::string::npos) break;

        XmlNode node;
        node.open_tag = xml.substr(open, gt - open + 1);

        // 自闭合 <tag/>
        if (gt > open && xml[gt - 1] == '/') {
            out.push_back(node);
            pos = gt + 1;
            continue;
        }

        const std::string close_needle = "</" + tag + ">";
        const size_t close = xml.find(close_needle, gt + 1);
        if (close == std::string::npos) break;

        node.inner = xml.substr(gt + 1, close - gt - 1);
        out.push_back(std::move(node));
        pos = close + close_needle.size();
    }
    return out;
}

std::string xmlFirst(const std::string& xml, const std::string& tag) {
    const auto nodes = xmlNodes(xml, tag);
    return nodes.empty() ? std::string() : nodes.front().inner;
}

// 从开标签里取属性值：<ty id="1"> + "id" -> "1"
std::string xmlAttr(const std::string& open_tag, const std::string& name) {
    const std::string needle = name + "=";
    size_t pos = open_tag.find(needle);
    if (pos == std::string::npos) return {};

    pos += needle.size();
    if (pos >= open_tag.size()) return {};

    const char quote = open_tag[pos];
    if (quote != '"' && quote != '\'') return {};

    const size_t end = open_tag.find(quote, pos + 1);
    if (end == std::string::npos) return {};
    return open_tag.substr(pos + 1, end - pos - 1);
}

void decodeEntities(std::string& text) {
    struct Pair { const char* from; const char* to; };
    static const Pair kPairs[] = {
        {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"},
        {"&quot;", "\""}, {"&apos;", "'"}, {"&nbsp;", " "},
    };
    for (const auto& pair : kPairs) {
        size_t pos = 0;
        const std::string from = pair.from;
        while ((pos = text.find(from, pos)) != std::string::npos) {
            text.replace(pos, from.size(), pair.to);
            pos += std::strlen(pair.to);
        }
    }
}

// 去掉 CDATA 包裹与首尾空白，解实体
std::string cleanText(const std::string& raw) {
    std::string text = raw;

    const std::string cdata_open = "<![CDATA[";
    if (text.compare(0, cdata_open.size(), cdata_open) == 0) {
        const size_t close = text.rfind("]]>");
        if (close != std::string::npos && close > cdata_open.size()) {
            text = text.substr(cdata_open.size(), close - cdata_open.size());
        }
    }

    decodeEntities(text);
    return str::trim(text);
}

// 正文是 XML 还是 JSON：看首个非空白字符
bool looksLikeXml(const std::string& body) {
    const std::string head = str::trim(body.substr(0, 32));
    return !head.empty() && head[0] == '<';
}

std::string firstNonEmpty(const std::string& a, const std::string& b) {
    return a.empty() ? b : a;
}

// ----------------------------------------------------------------
// 播放串规整
//
// 苹果CMS 的 vod_play_url 是 "第01集$http://a.m3u8#第02集$http://b.m3u8"，
// 多线路用 $$$ 分隔。TVBox 契约原样透传，这里只做两件兜底：
//   1. 缺 vod_play_url 但有 vod_url 时补上
//   2. 集数里没有 $ 时，用 "第N集$" 前缀补齐，避免壳解不出来
// ----------------------------------------------------------------
std::string normalizePlayUrl(const std::string& raw) {
    if (raw.empty()) return raw;

    // 已经有 $ 说明是标准结构
    if (raw.find('$') != std::string::npos) return raw;

    // 纯 URL 列表：按 # 切开逐条补前缀
    std::string out;
    const auto parts = str::split(raw, "#");
    for (size_t i = 0; i < parts.size(); ++i) {
        const std::string item = str::trim(parts[i]);
        if (item.empty()) continue;
        if (!out.empty()) out += "#";
        if (item.size() > 4 && (item.compare(0, 4, "http") == 0)) {
            out += "第" + std::to_string(i + 1) + "集$" + item;
        } else {
            out += item;
        }
    }
    return out.empty() ? raw : out;
}

// 从一条 list 元素里取播放信息（JSON 源用）
void appendPlayInfo(JsonBuilder& builder, const JsonValue& item) {
    std::string from = item.get("vod_play_from").asString();
    std::string url  = item.get("vod_play_url").asString();

    if (from.empty()) {
        const std::string alt = item.get("play_from").asString();
        if (!alt.empty()) from = alt;
    }
    if (url.empty()) {
        const std::string alt = item.get("play_url").asString();
        if (!alt.empty()) url = alt;
    }
    if (url.empty()) {
        const std::string alt = item.get("vod_url").asString();
        if (!alt.empty()) url = alt;
    }
    if (from.empty() && !url.empty()) from = "线路1";

    builder.key("vod_play_from").value(from);
    builder.key("vod_play_url").value(normalizePlayUrl(url));
}

} // namespace

// ============================================================================
// CmsSource
// ============================================================================

CmsSource::CmsSource() = default;
CmsSource::~CmsSource() = default;

bool CmsSource::load(const SourceConfig& config, const std::string& user_agent,
                     int timeout_ms, bool verify_ssl, std::string* error) {
    config_ = config;
    timeout_ms_ = timeout_ms > 0 ? timeout_ms : 15000;

    http_.setUserAgent(user_agent);
    http_.setTimeoutMs(timeout_ms_);
    http_.setVerifySsl(verify_ssl);

    if (config_.api.empty()) {
        last_error_ = "api 为空";
        if (error != nullptr) *error = last_error_;
        return false;
    }

    TVBOX_LOGI(kTag, "CMS 源 %s 已就绪：%s（type=%d）", config_.key.c_str(),
               config_.name.c_str(), config_.type);
    return true;
}

std::string CmsSource::buildUrl(
    const std::vector<std::pair<std::string, std::string>>& params) const {
    const auto endpoint = config_.api.substr(0, config_.api.find('#'));
    const auto query_start = endpoint.find('?');
    std::string url = endpoint.substr(0, query_start);
    std::vector<std::string> query;
    if (query_start != std::string::npos) {
        for (auto entry : str::split(endpoint.substr(query_start + 1), "&")) {
            if (entry.empty()) continue;
            const auto name = str::urlDecode(entry.substr(0, entry.find('=')));
            const bool replaced = std::any_of(params.begin(), params.end(), [&](const auto& param) {
                return param.first == name && !param.second.empty();
            });
            if (!replaced) query.push_back(std::move(entry));
        }
    }
    for (const auto& kv : params) {
        if (kv.second.empty()) continue;
        query.push_back(str::urlEncode(kv.first) + "=" + str::urlEncode(kv.second));
    }
    if (!query.empty()) url += '?' + str::join(query, "&");
    return url;
}

const char* CmsSource::listAction() const {
    return config_.type == 0 ? "videolist" : "detail";
}

std::string CmsSource::fetch(const std::string& url) {
    last_error_.clear();

    const HttpResponse response = http_.get(url);
    if (!response.ok()) {
        last_error_ = "请求失败：" + response.describe();
        TVBOX_LOGW(kTag, "%s 请求 %s 失败：%s", config_.key.c_str(), url.c_str(),
                   response.describe().c_str());
        return {};
    }
    return response.body();
}

// ----------------------------------------------------------------
// JSON → TVBox 契约
// ----------------------------------------------------------------

namespace {

std::string normalizeJson(const JsonValue& root, bool want_class, bool want_detail) {
    JsonBuilder builder;
    builder.beginObject();

    if (want_class) {
        const JsonValue& classes = root.get("class");
        builder.key("class").beginArray();
        for (size_t i = 0; i < classes.size(); ++i) {
            const JsonValue& item = classes.at(i);
            if (!item.isObject()) continue;

            const std::string id = firstNonEmpty(item.get("type_id").asString(),
                                                 item.get("id").asString());
            if (id.empty()) continue;
            const std::string name = firstNonEmpty(item.get("type_name").asString(),
                                                   item.get("name").asString());

            builder.beginObject();
            builder.key("type_id").value(id);
            builder.key("type_name").value(name.empty() ? id : name);
            builder.endObject();
        }
        builder.endArray();
    }

    const JsonValue& list = root.get("list");
    builder.key("list").beginArray();
    for (size_t i = 0; i < list.size(); ++i) {
        const JsonValue& item = list.at(i);
        if (!item.isObject()) continue;

        const std::string id = firstNonEmpty(item.get("vod_id").asString(),
                                             item.get("id").asString());
        const std::string name = firstNonEmpty(item.get("vod_name").asString(),
                                               item.get("name").asString());
        if (id.empty() && name.empty()) continue;

        builder.beginObject();
        builder.key("vod_id").value(id);
        builder.key("vod_name").value(name);
        builder.key("vod_pic").value(firstNonEmpty(item.get("vod_pic").asString(),
                                                   item.get("pic").asString()));
        builder.key("vod_remarks").value(
            firstNonEmpty(item.get("vod_remarks").asString(),
                          firstNonEmpty(item.get("note").asString(),
                                        item.get("vod_serial").asString())));

        if (want_detail) {
            builder.key("vod_content").value(
                firstNonEmpty(item.get("vod_content").asString(),
                              item.get("vod_blurb").asString()));
            builder.key("vod_year").value(item.get("vod_year").asString());
            builder.key("vod_area").value(item.get("vod_area").asString());
            builder.key("vod_lang").value(item.get("vod_lang").asString());
            builder.key("vod_actor").value(item.get("vod_actor").asString());
            builder.key("vod_director").value(item.get("vod_director").asString());
            builder.key("type_name").value(item.get("vod_class").asString());
            appendPlayInfo(builder, item);
        }
        builder.endObject();
    }
    builder.endArray();

    builder.key("page").value(static_cast<int64_t>(root.get("page").asInt(1)));
    builder.key("pagecount").value(static_cast<int64_t>(root.get("pagecount").asInt(1)));
    builder.key("total").value(static_cast<int64_t>(root.get("total").asInt(0)));
    builder.endObject();

    return builder.str();
}

// ----------------------------------------------------------------
// XML（苹果CMS rss 结构）→ TVBox 契约
//
// <rss><list page="1" pagecount="10" recordcount="200">
//   <video><id>1</id><name>x</name><pic>..</pic><note>HD</note>
//     <dl><dd flag="ffm3u8">第1集$http://..</dd></dl></video>
// </list><class><ty id="1">电影</ty></class></rss>
// ----------------------------------------------------------------
std::string normalizeXml(const std::string& body, bool want_class, bool want_detail) {
    JsonBuilder builder;
    builder.beginObject();

    if (want_class) {
        builder.key("class").beginArray();
        const auto class_blocks = xmlNodes(body, "class");
        for (const auto& block : class_blocks) {
            const auto tys = xmlNodes(block.inner, "ty");
            for (const auto& ty : tys) {
                std::string id = xmlAttr(ty.open_tag, "id");
                const std::string name = cleanText(ty.inner);
                if (id.empty()) id = name;
                if (id.empty()) continue;

                builder.beginObject();
                builder.key("type_id").value(id);
                builder.key("type_name").value(name.empty() ? id : name);
                builder.endObject();
            }
        }
        builder.endArray();
    }

    builder.key("list").beginArray();
    const auto videos = xmlNodes(body, "video");
    for (const auto& video : videos) {
        const std::string id   = cleanText(xmlFirst(video.inner, "id"));
        const std::string name = cleanText(xmlFirst(video.inner, "name"));
        if (id.empty() && name.empty()) continue;

        builder.beginObject();
        builder.key("vod_id").value(id);
        builder.key("vod_name").value(name);
        builder.key("vod_pic").value(cleanText(xmlFirst(video.inner, "pic")));
        builder.key("vod_remarks").value(cleanText(xmlFirst(video.inner, "note")));

        if (want_detail) {
            builder.key("vod_content").value(cleanText(xmlFirst(video.inner, "des")));
            builder.key("vod_year").value(cleanText(xmlFirst(video.inner, "year")));
            builder.key("vod_area").value(cleanText(xmlFirst(video.inner, "area")));
            builder.key("vod_lang").value(cleanText(xmlFirst(video.inner, "lang")));
            builder.key("vod_actor").value(cleanText(xmlFirst(video.inner, "actor")));
            builder.key("vod_director").value(cleanText(xmlFirst(video.inner, "director")));

            // <dl><dd flag="ffm3u8">...播放串...</dd><dd flag="other">..</dd></dl>
            std::string from_list;
            std::string url_list;
            const auto dls = xmlNodes(video.inner, "dl");
            for (const auto& dl : dls) {
                const auto dds = xmlNodes(dl.inner, "dd");
                for (const auto& dd : dds) {
                    std::string flag = xmlAttr(dd.open_tag, "flag");
                    std::string play = cleanText(dd.inner);
                    if (play.empty()) continue;
                    if (flag.empty()) flag = "线路" + std::to_string(
                        str::split(from_list, "$$$").size() + 1);

                    if (!from_list.empty()) from_list += "$$$";
                    from_list += flag;
                    if (!url_list.empty()) url_list += "$$$";
                    url_list += normalizePlayUrl(play);
                }
            }
            builder.key("vod_play_from").value(from_list);
            builder.key("vod_play_url").value(url_list);
        }
        builder.endObject();
    }
    builder.endArray();

    // 分页信息在 <list> 标签属性上
    int64_t page = 1, pagecount = 1, total = 0;
    const auto list_nodes = xmlNodes(body, "list");
    if (!list_nodes.empty()) {
        page = ::atoll(xmlAttr(list_nodes.front().open_tag, "page").c_str());
        pagecount = ::atoll(xmlAttr(list_nodes.front().open_tag, "pagecount").c_str());
        total = ::atoll(xmlAttr(list_nodes.front().open_tag, "recordcount").c_str());
        if (page <= 0) page = 1;
        if (pagecount <= 0) pagecount = 1;
    }

    builder.key("page").value(page);
    builder.key("pagecount").value(pagecount);
    builder.key("total").value(total);
    builder.endObject();

    return builder.str();
}

} // namespace

std::string CmsSource::normalize(const std::string& body, Mode mode) {
    if (body.empty()) return {};

    const bool want_class  = (mode == Mode::Home);
    const bool want_detail = (mode == Mode::Detail);

    if (looksLikeXml(body)) {
        return normalizeXml(body, want_class, want_detail);
    }

    JsonValue root;
    std::string parse_error;
    if (!JsonParser::parse(body, root, &parse_error)) {
        last_error_ = "响应不是合法 JSON/XML：" + parse_error;
        return {};
    }
    if (!root.isObject()) {
        last_error_ = "响应顶层不是对象";
        return {};
    }
    return normalizeJson(root, want_class, want_detail);
}

// ----------------------------------------------------------------
// ISource 实现
// ----------------------------------------------------------------

std::string CmsSource::homeContent(bool /*filter*/) {
    // 首页直接请求 api 本身；站点会一并返回 class 与第一页 list
    const std::string body = fetch(config_.api);
    if (body.empty()) return {};
    return normalize(body, Mode::Home);
}

std::string CmsSource::categoryContent(const std::string& tid, const std::string& page,
                                       bool /*filter*/, const std::string& extend_json) {
    std::vector<std::pair<std::string, std::string>> params = {
        {"ac", listAction()},
        {"t", tid},
        {"pg", page.empty() ? "1" : page},
    };
    // 筛选参数：extend_json 形如 {"area":"大陆"}，苹果CMS 用 f 传
    JsonValue filters;
    if (!extend_json.empty() && JsonParser::parse(extend_json, filters) &&
        filters.isObject() && filters.size() > 0) {
        params.emplace_back("f", extend_json);
    }

    const std::string body = fetch(buildUrl(params));
    if (body.empty()) return {};
    return normalize(body, Mode::List);
}

std::string CmsSource::detailContent(const std::vector<std::string>& ids) {
    if (ids.empty()) {
        last_error_ = "detailContent：ids 为空";
        return {};
    }
    const std::string joined = str::join(ids, ",");

    const std::string body = fetch(buildUrl({{"ac", listAction()}, {"ids", joined}}));
    if (body.empty()) return {};
    return normalize(body, Mode::Detail);
}

std::string CmsSource::homeVideoContent() {
    last_error_ = "homeVideoContent requires a JAR Spider source";
    return {};
}

std::string CmsSource::liveContent(const std::string& /*url*/) {
    last_error_ = "liveContent requires a JAR Spider source";
    return {};
}

std::string CmsSource::searchContent(const std::string& keyword, bool /*quick*/,
                                     const std::string& page) {
    const std::string body = fetch(buildUrl({{"ac", listAction()}, {"wd", keyword}, {"pg", page}}));
    if (body.empty()) return {};
    return normalize(body, Mode::List);
}

std::string CmsSource::playerContent(const std::string& flag, const std::string& id,
                                     const std::vector<std::string>& /*vip_flags*/) {
    // CMS 源的播放地址在 detail 阶段已拿到，这里 id 就是直链，直接交给壳
    JsonBuilder builder;
    builder.beginObject();
    builder.key("parse").value(0);
    builder.key("playUrl").value("");
    builder.key("url").value(id);
    builder.key("flag").value(flag);
    builder.key("header").value("");
    builder.endObject();
    return builder.str();
}

} // namespace tvbox
