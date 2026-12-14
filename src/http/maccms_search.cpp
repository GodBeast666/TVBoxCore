#include "http/maccms_search.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <vector>

#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {
namespace http {
namespace {

const char* kTag = "http/maccms";

// 拦截页通常只有几十字节，超过这个长度说明是正常响应，不再当 WAF 拦截处理。
constexpr std::size_t kMaxBlockedBody = 512;

std::string lowerAscii(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

std::string trimCopy(const std::string& text) {
    const std::size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return std::string();
    const std::size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

bool isNameChar(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return std::isalnum(u) != 0 || c == '-' || c == '_' || c == ':' || c == '.';
}

std::string percentEncode(const std::string& text) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size() * 3);
    for (const unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
            continue;
        }
        out.push_back('%');
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0f]);
    }
    return out;
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool percentDecode(const std::string& text, std::string& out) {
    std::string decoded;
    decoded.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const int hi = hexValue(text[i + 1]);
            const int lo = hexValue(text[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        if (text[i] == '+') {
            decoded.push_back(' ');
            continue;
        }
        decoded.push_back(text[i]);
    }
    out = std::move(decoded);
    return true;
}

// scheme://host[:port]
std::string urlOrigin(const std::string& url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) return std::string();
    const std::size_t host_end = url.find_first_of("/?#", scheme + 3);
    return host_end == std::string::npos ? url : url.substr(0, host_end);
}

std::string urlPath(const std::string& url) {
    const std::size_t scheme = url.find("://");
    const std::size_t search_from = scheme == std::string::npos ? 0 : scheme + 3;
    const std::size_t start = url.find_first_of("/?#", search_from);
    if (start == std::string::npos || url[start] != '/') return std::string("/");
    const std::size_t end = url.find_first_of("?#", start);
    return url.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

bool queryParam(const std::string& query, const std::string& name, std::string& value) {
    std::size_t pos = 0;
    while (pos <= query.size()) {
        const std::size_t next = query.find('&', pos);
        const std::string pair = query.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.compare(0, eq, name) == 0) {
            value = pair.substr(eq + 1);
            return true;
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    return false;
}

// 在标签文本里取属性值，兼容 name="v"、name='v'、name=v 三种写法。
bool attribute(const std::string& tag, const std::string& name, std::string& value) {
    std::size_t pos = 0;
    while ((pos = tag.find(name, pos)) != std::string::npos) {
        const std::size_t begin = pos;
        std::size_t cursor = begin + name.size();
        if (begin > 0 && isNameChar(tag[begin - 1])) {
            pos = cursor;
            continue;
        }
        while (cursor < tag.size() && std::isspace(static_cast<unsigned char>(tag[cursor]))) ++cursor;
        if (cursor >= tag.size() || tag[cursor] != '=') {
            pos = cursor;
            continue;
        }
        ++cursor;
        while (cursor < tag.size() && std::isspace(static_cast<unsigned char>(tag[cursor]))) ++cursor;
        if (cursor >= tag.size()) return false;
        const char quote = tag[cursor];
        if (quote == '"' || quote == '\'') {
            const std::size_t end = tag.find(quote, cursor + 1);
            if (end == std::string::npos) return false;
            value = tag.substr(cursor + 1, end - cursor - 1);
            return true;
        }
        const std::size_t end = tag.find_first_of(" \t\r\n>", cursor);
        value = tag.substr(cursor, end == std::string::npos ? std::string::npos : end - cursor);
        return true;
    }
    return false;
}

std::string htmlUnescape(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '&') {
            out.push_back(text[i]);
            continue;
        }
        const std::size_t semi = text.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 10) {
            out.push_back(text[i]);
            continue;
        }
        const std::string entity = text.substr(i + 1, semi - i - 1);
        if (entity == "amp") out.push_back('&');
        else if (entity == "lt") out.push_back('<');
        else if (entity == "gt") out.push_back('>');
        else if (entity == "quot") out.push_back('"');
        else if (entity == "apos" || entity == "#39") out.push_back('\'');
        else if (entity == "nbsp") out.push_back(' ');
        else if (entity.size() > 1 && entity[0] == '#' &&
                 std::all_of(entity.begin() + 1, entity.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
            const long code = std::strtol(entity.c_str() + 1, nullptr, 10);
            if (code > 0 && code < 128) {
                out.push_back(static_cast<char>(code));
            }
        } else {
            out.append(text, i, semi - i + 1);
        }
        i = semi;
    }
    return trimCopy(out);
}

std::string jsonEscape(const std::string& text) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(text.size() + 8);
    for (const unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(kHex[c >> 4]);
                    out.push_back(kHex[c & 0x0f]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

}  // namespace

bool isWafBlockedResponse(const HttpResponse& response) {
    if (response.hasError() || response.statusCode() != 403) return false;
    const std::string& body = response.body();
    if (body.empty() || body.size() > kMaxBlockedBody) return false;
    const std::string lower = lowerAscii(body);
    return lower.find("blocked by waf") != std::string::npos ||
           lower.find("waf rule") != std::string::npos ||
           lower.find("browser verification required") != std::string::npos;
}

bool extractSuggestQuery(const std::string& url, std::string& keyword, int& page) {
    const std::string path = urlPath(url);
    if (path.find("/ajax/") == std::string::npos) return false;
    const std::size_t mark = url.find('?');
    if (mark == std::string::npos) return false;
    std::string query = url.substr(mark + 1);
    const std::size_t fragment = query.find('#');
    if (fragment != std::string::npos) query.resize(fragment);

    std::string value;
    if (!queryParam(query, "wd", value) && !queryParam(query, "keyword", value) &&
        !queryParam(query, "searchkey", value)) {
        return false;
    }
    std::string decoded;
    percentDecode(value, decoded);
    keyword = trimCopy(decoded);
    if (keyword.empty()) return false;

    page = 1;
    if (queryParam(query, "page", value)) {
        const int parsed = std::atoi(value.c_str());
        if (parsed > 0) page = parsed;
    }
    return true;
}

std::vector<std::string> suggestFallbackUrls(const std::string& url, const std::string& keyword, int page) {
    std::vector<std::string> urls;
    const std::string origin = urlOrigin(url);
    if (origin.empty()) return urls;
    const std::string encoded = percentEncode(keyword);
    const std::string page_text = std::to_string(page > 0 ? page : 1);
    urls.push_back(origin + "/search/" + encoded + "----------" + page_text + "---.html");
    urls.push_back(origin + "/index.php/vod/search/wd/" + encoded + ".html");
    urls.push_back(origin + "/vendor/vod/search/wd/" + encoded + ".html");
    urls.push_back(origin + "/vodsearch/" + encoded + "----------" + page_text + "---.html");
    urls.push_back(origin + "/index.php/vod/search.html?wd=" + encoded);
    return urls;
}

bool synthesizeSuggestJson(const std::string& html, std::string& json_out) {
    struct Item {
        std::string id;
        std::string name;
        std::string pic;
        std::string remarks;
    };

    std::vector<Item> items;
    std::size_t pos = 0;
    while (pos < html.size()) {
        const std::size_t open = html.find("<a", pos);
        if (open == std::string::npos) break;
        const std::size_t close = html.find('>', open);
        if (close == std::string::npos) break;
        const std::string tag = html.substr(open, close - open + 1);
        pos = close + 1;

        std::string href;
        if (!attribute(tag, "href", href)) continue;

        // 详情链接形如 /detail/714891218.html
        const std::size_t detail = href.find("/detail/");
        if (detail == std::string::npos) continue;
        const std::size_t digits = detail + 8;
        std::size_t id_end = digits;
        while (id_end < href.size() && std::isdigit(static_cast<unsigned char>(href[id_end]))) ++id_end;
        if (id_end == digits) continue;
        const std::string id = href.substr(digits, id_end - digits);

        bool duplicate = false;
        for (const Item& existing : items) {
            if (existing.id == id) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;

        Item item;
        item.id = id;

        std::string name;
        if (attribute(tag, "title", name)) item.name = htmlUnescape(name);
        if (item.name.empty()) {
            const std::size_t text_end = html.find("</a>", close);
            if (text_end != std::string::npos) {
                item.name = htmlUnescape(html.substr(close + 1, text_end - close - 1));
            }
        }

        for (const char* key : {"data-original", "data-src", "src"}) {
            std::string pic;
            if (attribute(tag, key, pic) && !pic.empty()) {
                item.pic = htmlUnescape(pic);
                break;
            }
        }

        // 备注在缩略图锚点内的 span.pic-text 中，向后找一小段窗口即可覆盖。
        const std::size_t window_end = std::min(html.size(), close + 1200);
        const std::string window = html.substr(close, window_end - close);
        const std::size_t marker = lowerAscii(window).find("pic-text");
        if (marker != std::string::npos) {
            const std::size_t span_open = window.find('>', marker);
            const std::size_t span_end = span_open == std::string::npos ? std::string::npos : window.find("</span>", span_open);
            if (span_open != std::string::npos && span_end != std::string::npos) {
                item.remarks = htmlUnescape(window.substr(span_open + 1, span_end - span_open - 1));
            }
        }

        if (item.name.empty()) item.name = id;
        items.push_back(std::move(item));
    }

    if (items.empty()) {
        TVBOX_LOGD(kTag, "Search fallback page contained no item links");
        return false;
    }

    std::string json = "{\"code\":1,\"msg\":\"ok\",\"list\":[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i != 0) json.push_back(',');
        json += "{\"vod_id\":\"" + jsonEscape(items[i].id) + "\",\"vod_name\":\"" +
                jsonEscape(items[i].name) + "\",\"vod_pic\":\"" + jsonEscape(items[i].pic) +
                "\",\"vod_remarks\":\"" + jsonEscape(items[i].remarks) + "\"}";
    }
    json += "]}";
    json_out = std::move(json);
    TVBOX_LOGD(kTag, "Search fallback produced %zu items", items.size());
    return true;
}

}  // namespace http
}  // namespace tvbox
