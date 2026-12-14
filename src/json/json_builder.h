#pragma once

#include <string>
#include <vector>

#include "json/json_parser.h"

namespace tvbox {

// 序列化：把 JsonValue 输出为 JSON 文本
std::string toJson(const JsonValue& value, bool pretty = false);

// 流式构造器：链式调用拼装 JSON，避免手写字符串转义错误
//   JsonBuilder b;
//   b.beginObject().key("name").value("tvbox").key("n").value(1).endObject();
//   std::string text = b.str();
class JsonBuilder {
public:
    JsonBuilder& beginObject();
    JsonBuilder& endObject();
    JsonBuilder& beginArray();
    JsonBuilder& endArray();

    JsonBuilder& key(const std::string& name);

    JsonBuilder& value(const std::string& text);
    JsonBuilder& value(const char* text);
    JsonBuilder& value(int32_t number);
    JsonBuilder& value(int64_t number);
    JsonBuilder& value(double number);
    JsonBuilder& value(bool flag);
    JsonBuilder& nullValue();

    // 直接嵌入一个已构造好的 JSON 值
    JsonBuilder& raw(const std::string& json_text);

    const std::string& str() const { return buffer_; }
    void clear() { buffer_.clear(); stack_.clear(); }

    // 字符串转义（含控制字符与引号）
    static std::string escape(const std::string& text);

private:
    void prepareValue();

    std::string buffer_;
    std::vector<bool> stack_;       // true = object, false = array
    bool pending_key_ = false;
    std::vector<bool> first_;       // 每层是否还没有元素
};

} // namespace tvbox
