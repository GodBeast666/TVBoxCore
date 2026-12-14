#include "json/json_parser.h"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "utils/string_utils.h"

namespace tvbox {

namespace {

const JsonValue& nullValue() {
    static const JsonValue value;
    return value;
}

int g_max_depth = 64;

class Parser {
public:
    Parser(const std::string& text, size_t offset = 0) : text_(text), pos_(offset) {}
    size_t position() const { return pos_; }

    bool run(JsonValue& out, std::string* error, bool require_end = true) {
        skipSpace();
        if (!parseValue(out, 0)) {
            if (error != nullptr) *error = error_;
            return false;
        }
        if (!require_end) return true;
        skipSpace();
        if (pos_ < text_.size()) {
            if (error != nullptr) *error = "多余的内容（偏移 " + std::to_string(pos_) + "）";
            return false;
        }
        return true;
    }

private:
    void skipSpace() {
        while (pos_ < text_.size()) {
            char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else if (c == '/' && pos_ + 1 < text_.size() && text_[pos_ + 1] == '/') {
                // 容忍行注释（部分源站返回的伪 JSON 会带）
                pos_ += 2;
                while (pos_ < text_.size() && text_[pos_] != '\n') ++pos_;
            } else {
                break;
            }
        }
    }

    bool fail(const std::string& message) {
        error_ = message + "（偏移 " + std::to_string(pos_) + "）";
        return false;
    }

    bool parseValue(JsonValue& out, int depth) {
        if (depth > g_max_depth) return fail("嵌套层次过深");
        if (pos_ >= text_.size()) return fail("意外的结尾");

        char c = text_[pos_];
        switch (c) {
            case '{': return parseObject(out, depth);
            case '[': return parseArray(out, depth);
            case '"': {
                std::string text;
                if (!parseString(text)) return false;
                out = JsonValue::makeString(text);
                return true;
            }
            case 't':
                if (match("true")) {
                    out = JsonValue::makeBool(true);
                    return true;
                }
                return fail("非法字面量");
            case 'f':
                if (match("false")) {
                    out = JsonValue::makeBool(false);
                    return true;
                }
                return fail("非法字面量");
            case 'n':
                if (match("null")) {
                    out = JsonValue::makeNull();
                    return true;
                }
                return fail("非法字面量");
            default:
                return parseNumber(out);
        }
    }

    bool match(const char* literal) {
        size_t len = std::strlen(literal);
        if (text_.compare(pos_, len, literal) != 0) return false;
        pos_ += len;
        return true;
    }

    bool parseObject(JsonValue& out, int depth) {
        out = JsonValue::makeObject();
        ++pos_;     // '{'
        skipSpace();

        if (pos_ < text_.size() && text_[pos_] == '}') {
            ++pos_;
            return true;
        }

        while (true) {
            skipSpace();
            if (pos_ >= text_.size()) return fail("对象未闭合");
            if (text_[pos_] == '}') {     // 容忍尾逗号
                ++pos_;
                return true;
            }
            if (text_[pos_] != '"') return fail("对象键必须是字符串");

            std::string key;
            if (!parseString(key)) return false;

            skipSpace();
            if (pos_ >= text_.size() || text_[pos_] != ':') return fail("缺少冒号");
            ++pos_;

            skipSpace();
            JsonValue value;
            if (!parseValue(value, depth + 1)) return false;
            out.set(key, value);

            skipSpace();
            if (pos_ >= text_.size()) return fail("对象未闭合");
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return fail("对象成员之间缺少逗号");
        }
    }

    bool parseArray(JsonValue& out, int depth) {
        out = JsonValue::makeArray();
        ++pos_;     // '['
        skipSpace();

        if (pos_ < text_.size() && text_[pos_] == ']') {
            ++pos_;
            return true;
        }

        while (true) {
            skipSpace();
            if (pos_ >= text_.size()) return fail("数组未闭合");
            if (text_[pos_] == ']') {     // 容忍尾逗号
                ++pos_;
                return true;
            }

            JsonValue value;
            if (!parseValue(value, depth + 1)) return false;
            out.push(value);

            skipSpace();
            if (pos_ >= text_.size()) return fail("数组未闭合");
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return fail("数组元素之间缺少逗号");
        }
    }

    bool parseString(std::string& out) {
        out.clear();
        if (pos_ >= text_.size() || text_[pos_] != '"') return fail("期望字符串");
        ++pos_;

        while (pos_ < text_.size()) {
            char c = text_[pos_++];
            if (c == '"') return true;

            if (c != '\\') {
                out.push_back(c);
                continue;
            }

            if (pos_ >= text_.size()) return fail("转义未结束");
            char esc = text_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (pos_ + 4 > text_.size()) return fail("\\u 转义不完整");
                    uint32_t cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = text_[pos_ + static_cast<size_t>(i)];
                        int digit = -1;
                        if (h >= '0' && h <= '9') digit = h - '0';
                        else if (h >= 'a' && h <= 'f') digit = h - 'a' + 10;
                        else if (h >= 'A' && h <= 'F') digit = h - 'A' + 10;
                        if (digit < 0) return fail("\\u 转义含非法字符");
                        cp = (cp << 4) | static_cast<uint32_t>(digit);
                    }
                    pos_ += 4;

                    // 代理对
                    uint32_t full = cp;
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 6 <= text_.size() &&
                        text_[pos_] == '\\' && text_[pos_ + 1] == 'u') {
                        uint32_t low = 0;
                        bool ok = true;
                        for (int i = 0; i < 4; ++i) {
                            char h = text_[pos_ + 2 + static_cast<size_t>(i)];
                            int digit = -1;
                            if (h >= '0' && h <= '9') digit = h - '0';
                            else if (h >= 'a' && h <= 'f') digit = h - 'a' + 10;
                            else if (h >= 'A' && h <= 'F') digit = h - 'A' + 10;
                            else { ok = false; break; }
                            low = (low << 4) | static_cast<uint32_t>(digit);
                        }
                        if (ok && low >= 0xDC00 && low <= 0xDFFF) {
                            full = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                            pos_ += 6;
                        }
                    }

                    if (full < 0x80) {
                        out.push_back(static_cast<char>(full));
                    } else if (full < 0x800) {
                        out.push_back(static_cast<char>(0xC0 | (full >> 6)));
                        out.push_back(static_cast<char>(0x80 | (full & 0x3F)));
                    } else if (full < 0x10000) {
                        out.push_back(static_cast<char>(0xE0 | (full >> 12)));
                        out.push_back(static_cast<char>(0x80 | ((full >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (full & 0x3F)));
                    } else {
                        out.push_back(static_cast<char>(0xF0 | (full >> 18)));
                        out.push_back(static_cast<char>(0x80 | ((full >> 12) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | ((full >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (full & 0x3F)));
                    }
                    break;
                }
                default:
                    return fail("未知的转义字符");
            }
        }
        return fail("字符串未闭合");
    }

    bool parseNumber(JsonValue& out) {
        size_t start = pos_;

        if (pos_ < text_.size() && (text_[pos_] == '-' || text_[pos_] == '+')) ++pos_;

        bool has_digit = false;
        while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
            ++pos_;
            has_digit = true;
        }

        bool is_float = false;
        if (pos_ < text_.size() && text_[pos_] == '.') {
            is_float = true;
            ++pos_;
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                ++pos_;
                has_digit = true;
            }
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '-' || text_[pos_] == '+')) ++pos_;
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
        }

        if (!has_digit) return fail("非法数字");

        std::string token = text_.substr(start, pos_ - start);
        if (is_float) {
            out = JsonValue::makeDouble(std::strtod(token.c_str(), nullptr));
        } else {
            // 超出 int64 时退化为 double
            errno = 0;
            char* end = nullptr;
            long long value = std::strtoll(token.c_str(), &end, 10);
            if (errno == ERANGE || end == nullptr || *end != '\0') {
                out = JsonValue::makeDouble(std::strtod(token.c_str(), nullptr));
            } else {
                out = JsonValue::makeInt(static_cast<int64_t>(value));
            }
        }
        return true;
    }

    const std::string& text_;
    size_t pos_ = 0;
    std::string error_;
};

} // namespace

// ============================================================================
// JsonValue
// ============================================================================

JsonValue JsonValue::makeNull() { return JsonValue(); }

JsonValue JsonValue::makeBool(bool value) {
    JsonValue v;
    v.type_ = JsonType::Bool;
    v.bool_value_ = value;
    return v;
}

JsonValue JsonValue::makeInt(int64_t value) {
    JsonValue v;
    v.type_ = JsonType::Number;
    v.int_value_ = value;
    v.double_value_ = static_cast<double>(value);
    v.is_integral_ = true;
    return v;
}

JsonValue JsonValue::makeDouble(double value) {
    JsonValue v;
    v.type_ = JsonType::Number;
    v.double_value_ = value;
    v.int_value_ = static_cast<int64_t>(value);
    v.is_integral_ = false;
    return v;
}

JsonValue JsonValue::makeString(const std::string& value) {
    JsonValue v;
    v.type_ = JsonType::String;
    v.string_value_ = value;
    return v;
}

JsonValue JsonValue::makeArray() {
    JsonValue v;
    v.type_ = JsonType::Array;
    return v;
}

JsonValue JsonValue::makeObject() {
    JsonValue v;
    v.type_ = JsonType::Object;
    return v;
}

bool JsonValue::asBool(bool def) const {
    switch (type_) {
        case JsonType::Bool: return bool_value_;
        case JsonType::Number: return int_value_ != 0 || double_value_ != 0.0;
        case JsonType::String: return string_value_ == "true" || string_value_ == "1";
        default: return def;
    }
}

int64_t JsonValue::asInt(int64_t def) const {
    switch (type_) {
        case JsonType::Number:
            return is_integral_ ? int_value_ : static_cast<int64_t>(double_value_);
        case JsonType::Bool:
            return bool_value_ ? 1 : 0;
        case JsonType::String: {
            const std::string& text = string_value_;
            if (text.empty()) return def;
            return str::parseLong(text, def);
        }
        default:
            return def;
    }
}

double JsonValue::asDouble(double def) const {
    switch (type_) {
        case JsonType::Number:
            return is_integral_ ? static_cast<double>(int_value_) : double_value_;
        case JsonType::Bool:
            return bool_value_ ? 1.0 : 0.0;
        case JsonType::String: {
            if (string_value_.empty()) return def;
            return str::parseDouble(string_value_, def);
        }
        default:
            return def;
    }
}

std::string JsonValue::asString(const std::string& def) const {
    switch (type_) {
        case JsonType::String: return string_value_;
        case JsonType::Number: return toStringValue();
        case JsonType::Bool: return bool_value_ ? "true" : "false";
        default: return def;
    }
}

std::string JsonValue::toStringValue() const {
    switch (type_) {
        case JsonType::Null: return std::string();
        case JsonType::Bool: return bool_value_ ? "true" : "false";
        case JsonType::String: return string_value_;
        case JsonType::Number:
            return is_integral_ ? std::to_string(int_value_) : str::formatDouble(double_value_);
        default: return std::string();
    }
}

size_t JsonValue::size() const {
    if (type_ == JsonType::Array) return array_.size();
    if (type_ == JsonType::Object) return object_.size();
    return 0;
}

bool JsonValue::empty() const { return size() == 0; }

const JsonValue& JsonValue::at(size_t index) const {
    if (type_ != JsonType::Array || index >= array_.size()) return nullValue();
    return array_[index];
}

void JsonValue::push(const JsonValue& value) {
    if (type_ != JsonType::Array) {
        *this = makeArray();
    }
    array_.push_back(value);
}

void JsonValue::clear() {
    array_.clear();
    object_.clear();
    string_value_.clear();
    type_ = JsonType::Null;
}

bool JsonValue::has(const std::string& key) const {
    if (type_ != JsonType::Object) return false;
    for (const auto& member : object_) {
        if (member.first == key) return true;
    }
    return false;
}

const JsonValue& JsonValue::get(const std::string& key) const {
    if (type_ == JsonType::Object) {
        for (const auto& member : object_) {
            if (member.first == key) return member.second;
        }
    }
    return nullValue();
}

void JsonValue::set(const std::string& key, const JsonValue& value) {
    if (type_ != JsonType::Object) {
        *this = makeObject();
    }
    for (auto& member : object_) {
        if (member.first == key) {
            member.second = value;
            return;
        }
    }
    object_.emplace_back(key, value);
}

bool JsonValue::remove(const std::string& key) {
    for (auto it = object_.begin(); it != object_.end(); ++it) {
        if (it->first == key) {
            object_.erase(it);
            return true;
        }
    }
    return false;
}

std::vector<std::string> JsonValue::keys() const {
    std::vector<std::string> result;
    result.reserve(object_.size());
    for (const auto& member : object_) {
        result.push_back(member.first);
    }
    return result;
}

const JsonValue& JsonValue::path(const std::string& dotted_path) const {
    if (dotted_path.empty()) return *this;

    const JsonValue* current = this;
    size_t start = 0;

    while (start <= dotted_path.size()) {
        size_t dot = dotted_path.find('.', start);
        std::string segment = (dot == std::string::npos)
                                  ? dotted_path.substr(start)
                                  : dotted_path.substr(start, dot - start);

        if (current->isArray()) {
            if (!str::isDigits(segment)) return nullValue();
            size_t index = static_cast<size_t>(str::parseInt(segment, -1));
            if (index == static_cast<size_t>(-1)) return nullValue();
            current = &current->at(index);
        } else if (current->isObject()) {
            current = &current->get(segment);
        } else {
            return nullValue();
        }

        if (dot == std::string::npos) break;
        start = dot + 1;
    }

    return *current;
}

std::string JsonValue::stringAt(const std::string& dotted_path, const std::string& def) const {
    const JsonValue& value = path(dotted_path);
    if (value.isNull()) return def;
    return value.asString(def);
}

int64_t JsonValue::intAt(const std::string& dotted_path, int64_t def) const {
    const JsonValue& value = path(dotted_path);
    if (value.isNull()) return def;
    return value.asInt(def);
}

double JsonValue::doubleAt(const std::string& dotted_path, double def) const {
    const JsonValue& value = path(dotted_path);
    if (value.isNull()) return def;
    return value.asDouble(def);
}

bool JsonValue::boolAt(const std::string& dotted_path, bool def) const {
    const JsonValue& value = path(dotted_path);
    if (value.isNull()) return def;
    return value.asBool(def);
}

// ============================================================================
// JsonParser
// ============================================================================

bool JsonParser::parse(const std::string& text, JsonValue& out, std::string* error) {
    Parser parser(text);
    return parser.run(out, error);
}

bool JsonParser::parsePrefix(const std::string& text, JsonValue& out) {
    return Parser(text).run(out, nullptr, false);
}

bool JsonParser::parseNext(const std::string& text, size_t& offset, JsonValue& out) {
    Parser parser(text, offset);
    if (!parser.run(out, nullptr, false)) return false;
    offset = parser.position();
    return true;
}

JsonValue JsonParser::parse(const std::string& text) {
    JsonValue value;
    if (!JsonParser::parse(text, value, nullptr)) return JsonValue();
    return value;
}

void JsonParser::setMaxDepth(int depth) {
    g_max_depth = depth < 1 ? 1 : depth;
}

} // namespace tvbox
