#include "utils/string_utils.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwctype>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace tvbox {
namespace str {

namespace {

bool isSpaceChar(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

// 解码一个 UTF-8 码点，返回消耗的字节数（非法序列返回 1）
size_t decodeUtf8(const std::string& s, size_t i, uint32_t& cp) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s.data());
    const size_t n = s.size();
    unsigned char b0 = p[i];

    if (b0 < 0x80) {
        cp = b0;
        return 1;
    }
    if ((b0 & 0xE0) == 0xC0 && i + 1 < n) {
        cp = (static_cast<uint32_t>(b0 & 0x1F) << 6) | (p[i + 1] & 0x3F);
        return (p[i + 1] & 0xC0) == 0x80 ? 2 : 1;
    }
    if ((b0 & 0xF0) == 0xE0 && i + 2 < n) {
        cp = (static_cast<uint32_t>(b0 & 0x0F) << 12) |
             (static_cast<uint32_t>(p[i + 1] & 0x3F) << 6) |
             (p[i + 2] & 0x3F);
        return ((p[i + 1] & 0xC0) == 0x80 && (p[i + 2] & 0xC0) == 0x80) ? 3 : 1;
    }
    if ((b0 & 0xF8) == 0xF0 && i + 3 < n) {
        cp = (static_cast<uint32_t>(b0 & 0x07) << 18) |
             (static_cast<uint32_t>(p[i + 1] & 0x3F) << 12) |
             (static_cast<uint32_t>(p[i + 2] & 0x3F) << 6) |
             (p[i + 3] & 0x3F);
        return 4;
    }

    cp = b0;
    return 1;
}

void encodeUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

const char kBase64Table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

} // namespace

// ============================================================================
// 基础处理
// ============================================================================

std::string trimLeft(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && isSpaceChar(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

std::string trimRight(const std::string& s) {
    size_t end = s.size();
    while (end > 0 && isSpaceChar(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(0, end);
}

std::string trim(const std::string& s) {
    return trimLeft(trimRight(s));
}

std::string toLower(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string toUpper(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

#if defined(_WIN32)
static char16_t mapCodeUnit(char16_t value, DWORD flags) {
    const wchar_t input = static_cast<wchar_t>(value);
    wchar_t output = input;
    if (LCMapStringEx(LOCALE_NAME_INVARIANT, flags, &input, 1, &output, 1, nullptr, nullptr, 0) != 1) {
        return value;
    }
    return static_cast<char16_t>(output);
}
#endif

char16_t upperCodeUnit(char16_t value) {
    if (value <= 0x7f) return static_cast<char16_t>(std::toupper(static_cast<unsigned char>(value)));
#if defined(_WIN32)
    return mapCodeUnit(value, LCMAP_UPPERCASE);
#else
    return static_cast<char16_t>(std::towupper(value));
#endif
}

char16_t lowerCodeUnit(char16_t value) {
    if (value <= 0x7f) return static_cast<char16_t>(std::tolower(static_cast<unsigned char>(value)));
#if defined(_WIN32)
    return mapCodeUnit(value, LCMAP_LOWERCASE);
#else
    return static_cast<char16_t>(std::towlower(value));
#endif
}

bool isLetterOrDigit(char16_t value) {
    if (value <= 0x7f) return std::isalnum(static_cast<unsigned char>(value)) != 0;
#if defined(_WIN32)
    const wchar_t input = static_cast<wchar_t>(value);
    WORD type = 0;
    return GetStringTypeW(CT_CTYPE1, &input, 1, &type) && (type & (C1_ALPHA | C1_DIGIT)) != 0;
#else
    return std::iswalnum(value) != 0;
#endif
}

bool startsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

int indexOf(const std::string& s, const std::string& sub, int from) {
    if (from < 0) from = 0;
    if (static_cast<size_t>(from) > s.size()) return -1;
    size_t pos = s.find(sub, static_cast<size_t>(from));
    return pos == std::string::npos ? -1 : static_cast<int>(pos);
}

int lastIndexOf(const std::string& s, const std::string& sub) {
    size_t pos = s.rfind(sub);
    return pos == std::string::npos ? -1 : static_cast<int>(pos);
}

std::string replaceAll(const std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;

    std::string out;
    out.reserve(s.size());
    size_t pos = 0;
    while (true) {
        size_t hit = s.find(from, pos);
        if (hit == std::string::npos) {
            out.append(s, pos, std::string::npos);
            break;
        }
        out.append(s, pos, hit - pos);
        out += to;
        pos = hit + from.size();
    }
    return out;
}

std::string replaceFirst(const std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t hit = s.find(from);
    if (hit == std::string::npos) return s;
    return s.substr(0, hit) + to + s.substr(hit + from.size());
}

std::vector<std::string> split(const std::string& s, const std::string& sep) {
    std::vector<std::string> parts;
    if (sep.empty()) {
        // 按单字符切分
        size_t start = 0;
        for (size_t i = 0; i <= s.size(); ++i) {
            if (i == s.size() || s[i] == sep[0]) {
                parts.push_back(s.substr(start, i - start));
                start = i + 1;
            }
        }
        return parts;
    }

    size_t pos = 0;
    while (true) {
        size_t hit = s.find(sep, pos);
        if (hit == std::string::npos) {
            parts.push_back(s.substr(pos));
            break;
        }
        parts.push_back(s.substr(pos, hit - pos));
        pos = hit + sep.size();
    }
    return parts;
}

std::string join(const std::vector<std::string>& parts, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += sep;
        out += parts[i];
    }
    return out;
}

std::string repeat(const std::string& s, int times) {
    std::string out;
    if (times <= 0) return out;
    out.reserve(s.size() * static_cast<size_t>(times));
    for (int i = 0; i < times; ++i) out += s;
    return out;
}

// ============================================================================
// 数值转换
// ============================================================================

int32_t parseInt(const std::string& s, int32_t def) {
    std::string t = trim(s);
    if (t.empty()) return def;

    try {
        size_t used = 0;
        long long value = std::stoll(t, &used, 10);
        if (used == 0) return def;
        return static_cast<int32_t>(value);
    } catch (...) {
        // Java 里 parseInt("12.7") 会失败，这里做宽松处理：取整数部分
        double d = 0.0;
        try {
            d = std::stod(t);
        } catch (...) {
            return def;
        }
        return static_cast<int32_t>(d);
    }
}

int64_t parseLong(const std::string& s, int64_t def) {
    std::string t = trim(s);
    if (t.empty()) return def;
    try {
        size_t used = 0;
        long long value = std::stoll(t, &used, 10);
        if (used == 0) return def;
        return value;
    } catch (...) {
        return def;
    }
}

double parseDouble(const std::string& s, double def) {
    std::string t = trim(s);
    if (t.empty()) return def;
    try {
        size_t used = 0;
        double value = std::stod(t, &used);
        if (used == 0) return def;
        return value;
    } catch (...) {
        return def;
    }
}

bool parseBool(const std::string& s, bool def) {
    std::string t = toLower(trim(s));
    if (t == "true" || t == "1") return true;
    if (t == "false" || t == "0") return false;
    return def;
}

bool isDigits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

std::string formatDouble(double value) {
    if (std::isnan(value)) return "NaN";
    if (std::isinf(value)) return value > 0 ? "Infinity" : "-Infinity";
    if (value == 0.0) return "0.0";

    char buffer[64];
    auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    std::string text(buffer, result.ptr);

    // std::to_chars 给出最短往返表示，这里调整为 Java 的书写习惯
    size_t exp_pos = text.find('e');
    if (exp_pos != std::string::npos) {
        std::string mantissa = text.substr(0, exp_pos);
        std::string exponent = text.substr(exp_pos + 1);
        if (mantissa.find('.') == std::string::npos) mantissa += ".0";
        if (!exponent.empty() && exponent[0] == '+') exponent.erase(0, 1);

        size_t digit_start = (!exponent.empty() && exponent[0] == '-') ? 1 : 0;
        while (exponent.size() > digit_start + 1 && exponent[digit_start] == '0') {
            exponent.erase(digit_start, 1);
        }
        return mantissa + "E" + exponent;
    }

    if (text.find('.') == std::string::npos) text += ".0";
    return text;
}

std::string formatFloat(float value) {
    return formatDouble(static_cast<double>(value));
}

// ============================================================================
// UTF-8 / UTF-16
// ============================================================================

size_t utf8Length(const std::string& s) {
    size_t count = 0;
    size_t i = 0;
    uint32_t cp = 0;
    while (i < s.size()) {
        i += decodeUtf8(s, i, cp);
        ++count;
    }
    return count;
}

size_t utf16Length(const std::string& s) {
    size_t count = 0;
    size_t i = 0;
    uint32_t cp = 0;
    while (i < s.size()) {
        i += decodeUtf8(s, i, cp);
        count += (cp >= 0x10000) ? 2 : 1;
    }
    return count;
}

std::u16string utf8ToUtf16(const std::string& s) {
    std::u16string out;
    out.reserve(s.size());

    size_t i = 0;
    uint32_t cp = 0;
    while (i < s.size()) {
        i += decodeUtf8(s, i, cp);
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

std::string utf16ToUtf8(const std::u16string& s) {
    std::string out;
    out.reserve(s.size());

    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t cu = s[i];
        if (cu >= 0xD800 && cu <= 0xDBFF && i + 1 < s.size()) {
            uint32_t next = s[i + 1];
            if (next >= 0xDC00 && next <= 0xDFFF) {
                uint32_t cp = 0x10000 + ((cu - 0xD800) << 10) + (next - 0xDC00);
                encodeUtf8(out, cp);
                ++i;
                continue;
            }
        }
        encodeUtf8(out, cu);
    }
    return out;
}

std::string normalizeUtf8Surrogates(const std::string& s) {
    auto surrogateAt = [&](size_t pos) -> uint32_t {
        if (s.size() - pos < 3 || static_cast<unsigned char>(s[pos]) != 0xED ||
            (static_cast<unsigned char>(s[pos + 1]) & 0xE0) != 0xA0 ||
            (static_cast<unsigned char>(s[pos + 2]) & 0xC0) != 0x80) return 0;
        uint32_t code = 0;
        decodeUtf8(s, pos, code);
        return code;
    };
    std::string result;
    size_t start = 0;
    for (size_t i = s.find('\xED'); i != std::string::npos; i = s.find('\xED', i + 1)) {
        const uint32_t high = surrogateAt(i);
        if (high == 0) continue;
        result.append(s, start, i - start);
        const uint32_t low = surrogateAt(i + 3);
        if (high <= 0xDBFF && low >= 0xDC00) {
            encodeUtf8(result, 0x10000 + ((high - 0xD800) << 10) + (low - 0xDC00));
            i += 3;
        } else {
            encodeUtf8(result, 0xFFFD);
        }
        start = i + 3;
        i = start - 1;
    }
    if (start == 0) return s;
    result.append(s, start, std::string::npos);
    return result;
}

std::string utf8Substr(const std::string& s, size_t start, size_t count) {
    size_t i = 0;
    size_t index = 0;
    uint32_t cp = 0;
    size_t begin_pos = std::string::npos;
    size_t end_pos = std::string::npos;

    while (i < s.size()) {
        if (index == start) begin_pos = i;
        if (index == start + count) {
            end_pos = i;
            break;
        }
        i += decodeUtf8(s, i, cp);
        ++index;
    }

    if (begin_pos == std::string::npos) return std::string();   // start 超出长度
    if (end_pos == std::string::npos) end_pos = s.size();

    return s.substr(begin_pos, end_pos - begin_pos);
}

bool isValidUtf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t need = 0;
        if (c < 0x80) need = 0;
        else if ((c & 0xE0) == 0xC0) need = 1;
        else if ((c & 0xF0) == 0xE0) need = 2;
        else if ((c & 0xF8) == 0xF0) need = 3;
        else return false;

        if (need > 0 && i + need >= s.size()) return false;
        for (size_t k = 1; k <= need; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        }
        i += need + 1;
    }
    return true;
}

// ============================================================================
// 编解码
// ============================================================================

std::string urlEncode(const std::string& s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);

    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());

    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hexValue(s[i + 1]);
            int lo = hexValue(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        if (s[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string base64Encode(const uint8_t* data, size_t len) {
    std::string out;
    out.reserve(((len + 2) / 3) * 4);

    size_t i = 0;
    while (i + 2 < len) {
        uint32_t triple = (static_cast<uint32_t>(data[i]) << 16) |
                          (static_cast<uint32_t>(data[i + 1]) << 8) |
                          data[i + 2];
        out.push_back(kBase64Table[(triple >> 18) & 0x3F]);
        out.push_back(kBase64Table[(triple >> 12) & 0x3F]);
        out.push_back(kBase64Table[(triple >> 6) & 0x3F]);
        out.push_back(kBase64Table[triple & 0x3F]);
        i += 3;
    }

    if (i < len) {
        uint32_t triple = static_cast<uint32_t>(data[i]) << 16;
        bool two = (i + 1 < len);
        if (two) triple |= static_cast<uint32_t>(data[i + 1]) << 8;

        out.push_back(kBase64Table[(triple >> 18) & 0x3F]);
        out.push_back(kBase64Table[(triple >> 12) & 0x3F]);
        out.push_back(two ? kBase64Table[(triple >> 6) & 0x3F] : '=');
        out.push_back('=');
    }

    return out;
}

std::string base64Encode(const std::string& s) {
    return base64Encode(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

bool base64Decode(const std::string& in, std::string& out) {
    out.clear();
    if (in.empty()) return true;

    int table[256];
    std::memset(table, -1, sizeof(table));
    for (int i = 0; i < 64; ++i) {
        table[static_cast<unsigned char>(kBase64Table[i])] = i;
    }

    uint32_t buffer = 0;
    int bits = 0;

    for (char ch : in) {
        if (ch == '=' || ch == '\n' || ch == '\r' || ch == ' ' || ch == '\t') continue;
        int value = table[static_cast<unsigned char>(ch)];
        if (value < 0) return false;

        buffer = (buffer << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
        }
    }
    return true;
}

std::string hexEncode(const uint8_t* data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[data[i] >> 4]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

bool hexDecode(const std::string& in, std::string& out) {
    out.clear();
    if (in.size() % 2 != 0) return false;
    out.reserve(in.size() / 2);

    for (size_t i = 0; i < in.size(); i += 2) {
        int hi = hexValue(in[i]);
        int lo = hexValue(in[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}

// ============================================================================
// 网页抓地址
// ============================================================================

namespace {

bool endsWithAny(const std::string& text, const std::vector<std::string>& suffixes) {
    for (const auto& suffix : suffixes) {
        if (text.size() >= suffix.size() &&
            text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

std::vector<std::string> extractUrls(const std::string& text, size_t limit) {
    // 资源类后缀一律跳过
    static const std::vector<std::string> kSkip = {
        ".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg", ".css", ".js", ".ico",
        ".woff", ".woff2", ".ttf", ".mp4", ".m3u8", ".apk"};

    // 出现这些词的地址更可能是接口
    static const std::vector<std::string> kHints = {
        ".json", "/tv", "api", "cfg", "config", "jar", "spider", "movie", "vod"};

    std::vector<std::pair<int, std::string>> scored;
    std::vector<std::string> seen;

    size_t pos = 0;
    while (pos < text.size()) {
        size_t start = std::string::npos;
        if (text.compare(pos, 7, "http://") == 0) start = pos;
        else if (text.compare(pos, 8, "https://") == 0) start = pos;

        if (start == std::string::npos) {
            ++pos;
            continue;
        }

        size_t end = start;
        while (end < text.size()) {
            const char c = text[end];
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == ':' || c == '/' || c == '.' ||
                            c == '-' || c == '_' || c == '?' || c == '=' || c == '&' ||
                            c == '%' || c == '~' || c == '+' || c == '#' || c == '@';
            if (!ok) break;
            ++end;
        }

        std::string url = text.substr(start, end - start);
        while (!url.empty() && (url.back() == '.' || url.back() == ',' || url.back() == ';')) {
            url.pop_back();
        }
        pos = end > start ? end : start + 1;

        if (url.size() < 12) continue;      // "http://a.b" 这种没意义
        if (endsWithAny(toLower(url), kSkip)) continue;

        bool duplicate = false;
        for (const auto& item : seen) {
            if (item == url) { duplicate = true; break; }
        }
        if (duplicate) continue;
        seen.push_back(url);

        const std::string lower = toLower(url);
        int score = 0;
        for (const auto& hint : kHints) {
            if (lower.find(hint) != std::string::npos) ++score;
        }
        scored.emplace_back(score, url);
    }

    std::stable_sort(scored.begin(), scored.end(),
                     [](const std::pair<int, std::string>& a,
                        const std::pair<int, std::string>& b) { return a.first > b.first; });

    std::vector<std::string> result;
    result.reserve(scored.size());
    for (const auto& item : scored) {
        if (result.size() >= limit) break;
        result.push_back(item.second);
    }
    return result;
}

bool looksLikeConfig(const std::string& text) {
    const std::string head = trim(text.substr(0, 4096));
    if (head.empty() || head[0] != '{') return false;

    // 只看开头一段，避免对超大内容做全量解析
    return head.find("\"sites\"") != std::string::npos ||
           head.find("\"urls\"") != std::string::npos ||
           head.find("\"spider\"") != std::string::npos ||
           head.find("\"parses\"") != std::string::npos ||
           head.find("\"lives\"") != std::string::npos;
}

// ----------------------------------------------------------------
// extractBase64Config
// ----------------------------------------------------------------

static const char* kConfigKeys[] = {
    "\"sites\"", "\"urls\"", "\"spider\"", "\"parses\"", "\"lives\""
};

static bool containsConfigKey(const std::string& s) {
    for (const char* k : kConfigKeys) {
        if (s.find(k) != std::string::npos) return true;
    }
    return false;
}

// 对长度 ≥ minLen 的 Base64 段（Latin-1 视图）逐段解码并检测
static std::string tryDecodeBase64Segments(const std::string& body, size_t minLen = 200) {
    // Base64 字母表判定
    auto isB64Char = [](unsigned char c) -> bool {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
               (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
    };

    const size_t n = body.size();
    size_t i = 0;
    while (i < n) {
        // skip non-base64
        if (!isB64Char(static_cast<unsigned char>(body[i]))) { ++i; continue; }
        // find run end
        size_t j = i;
        while (j < n && isB64Char(static_cast<unsigned char>(body[j]))) ++j;
        const size_t seg_len = j - i;
        if (seg_len >= minLen) {
            // decode this segment
            std::string seg = body.substr(i, seg_len);
            // pad to multiple of 4
            while (seg.size() % 4 != 0) seg += '=';
            // base64 decode
            static const int8_t kTab[256] = {
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
                52,53,54,55,56,57,58,59,60,61,-1,-1,-1, 0,-1,-1,
                -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
                15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
                -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
                41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
            };
            std::string decoded;
            decoded.reserve(seg.size() * 3 / 4);
            for (size_t k = 0; k + 3 < seg.size(); k += 4) {
                int8_t a = kTab[(unsigned char)seg[k]];
                int8_t b = kTab[(unsigned char)seg[k+1]];
                int8_t c = kTab[(unsigned char)seg[k+2]];
                int8_t d = kTab[(unsigned char)seg[k+3]];
                if (a < 0 || b < 0) break;
                decoded += (char)((a << 2) | (b >> 4));
                if (c >= 0) decoded += (char)(((b & 0xF) << 4) | (c >> 2));
                if (d >= 0) decoded += (char)(((c & 0x3) << 6) | d);
            }
            if (!decoded.empty() && decoded[0] == '{' && containsConfigKey(decoded))
                return decoded;
        }
        i = j;
    }
    return {};
}

std::string extractBase64Config(const std::string& body) {
    if (body.empty()) return {};

    // 1) Body 本身就是 JSON
    const std::string head = trim(body.substr(0, 64));
    if (!head.empty() && head[0] == '{' && containsConfigKey(body))
        return body;

    // 2) Body 包含嵌入的 Base64 配置块（如饭太硬 JPEG 外壳）
    std::string decoded = tryDecodeBase64Segments(body, 200);
    if (!decoded.empty()) return decoded;

    // 3) Body 是二进制，但 JSON 明文嵌在其中（如王二小 image/jpeg 但内容是 UTF-8 JSON）
    const size_t brace = body.find('{');
    if (brace != std::string::npos) {
        const size_t last = body.rfind('}');
        if (last > brace) {
            std::string candidate = body.substr(brace, last - brace + 1);
            if (containsConfigKey(candidate)) return candidate;
        }
    }

    return {};
}

} // namespace str
} // namespace tvbox
