#include "json/json_builder.h"

#include <cstdio>

#include "utils/string_utils.h"

namespace tvbox {

namespace {

void writeIndent(std::string& out, int level) {
    out.push_back('\n');
    out.append(static_cast<size_t>(level) * 2, ' ');
}

void serialize(const JsonValue& value, std::string& out, bool pretty, int level) {
    switch (value.type()) {
        case JsonType::Null:
            out += "null";
            return;

        case JsonType::Bool:
            out += value.asBool() ? "true" : "false";
            return;

        case JsonType::Number: {
            const std::string text = value.toStringValue();
            out += text;
            return;
        }

        case JsonType::String:
            out += '"';
            out += JsonBuilder::escape(value.asString());
            out += '"';
            return;

        case JsonType::Array: {
            const auto& items = value.items();
            if (items.empty()) {
                out += "[]";
                return;
            }
            out += '[';
            for (size_t i = 0; i < items.size(); ++i) {
                if (i > 0) out += ',';
                if (pretty) writeIndent(out, level + 1);
                serialize(items[i], out, pretty, level + 1);
            }
            if (pretty) writeIndent(out, level);
            out += ']';
            return;
        }

        case JsonType::Object: {
            const auto& members = value.members();
            if (members.empty()) {
                out += "{}";
                return;
            }
            out += '{';
            for (size_t i = 0; i < members.size(); ++i) {
                if (i > 0) out += ',';
                if (pretty) writeIndent(out, level + 1);
                out += '"';
                out += JsonBuilder::escape(members[i].first);
                out += "\":";
                if (pretty) out += ' ';
                serialize(members[i].second, out, pretty, level + 1);
            }
            if (pretty) writeIndent(out, level);
            out += '}';
            return;
        }
    }
}

} // namespace

std::string toJson(const JsonValue& value, bool pretty) {
    std::string out;
    out.reserve(256);
    serialize(value, out, pretty, 0);
    return out;
}

std::string JsonBuilder::escape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);

    for (unsigned char c : text) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                    out += buffer;
                } else {
                    out.push_back(static_cast<char>(c));    // UTF-8 原样输出
                }
                break;
        }
    }
    return out;
}

void JsonBuilder::prepareValue() {
    // 紧跟在 key 后面时，分隔符已由 key() 处理过
    if (pending_key_) {
        pending_key_ = false;
        return;
    }

    if (!stack_.empty()) {
        const size_t level = stack_.size() - 1;
        if (!first_[level]) {
            buffer_ += ',';
        }
        first_[level] = false;
    }
}

JsonBuilder& JsonBuilder::beginObject() {
    prepareValue();
    buffer_ += '{';
    stack_.push_back(true);
    first_.push_back(true);
    return *this;
}

JsonBuilder& JsonBuilder::endObject() {
    if (!stack_.empty()) {
        stack_.pop_back();
        first_.pop_back();
    }
    buffer_ += '}';
    return *this;
}

JsonBuilder& JsonBuilder::beginArray() {
    prepareValue();
    buffer_ += '[';
    stack_.push_back(false);
    first_.push_back(true);
    return *this;
}

JsonBuilder& JsonBuilder::endArray() {
    if (!stack_.empty()) {
        stack_.pop_back();
        first_.pop_back();
    }
    buffer_ += ']';
    return *this;
}

JsonBuilder& JsonBuilder::key(const std::string& name) {
    if (!stack_.empty()) {
        const size_t level = stack_.size() - 1;
        if (!first_[level]) {
            buffer_ += ',';
        }
        first_[level] = false;
    }
    buffer_ += '"';
    buffer_ += escape(name);
    buffer_ += "\":";
    pending_key_ = true;
    return *this;
}

JsonBuilder& JsonBuilder::value(const std::string& text) {
    prepareValue();
    buffer_ += '"';
    buffer_ += escape(text);
    buffer_ += '"';
    return *this;
}

JsonBuilder& JsonBuilder::value(const char* text) {
    return value(std::string(text != nullptr ? text : ""));
}

JsonBuilder& JsonBuilder::value(int32_t number) {
    prepareValue();
    buffer_ += std::to_string(number);
    return *this;
}

JsonBuilder& JsonBuilder::value(int64_t number) {
    prepareValue();
    buffer_ += std::to_string(number);
    return *this;
}

JsonBuilder& JsonBuilder::value(double number) {
    prepareValue();
    buffer_ += str::formatDouble(number);
    return *this;
}

JsonBuilder& JsonBuilder::value(bool flag) {
    prepareValue();
    buffer_ += flag ? "true" : "false";
    return *this;
}

JsonBuilder& JsonBuilder::nullValue() {
    prepareValue();
    buffer_ += "null";
    return *this;
}

JsonBuilder& JsonBuilder::raw(const std::string& json_text) {
    prepareValue();
    buffer_ += json_text;
    return *this;
}

} // namespace tvbox
