#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace tvbox {

enum class JsonType {
    Null,
    Bool,
    Number,
    String,
    Array,
    Object
};

// 轻量 JSON 值：对象成员保持插入顺序（与 Jackson/org.json 的输出一致）。
// 数字同时保留 int64 与 double 两种视图，整数值不会退化为 "1.0"。
class JsonValue {
public:
    JsonValue() = default;

    static JsonValue makeNull();
    static JsonValue makeBool(bool value);
    static JsonValue makeInt(int64_t value);
    static JsonValue makeDouble(double value);
    static JsonValue makeString(const std::string& value);
    static JsonValue makeArray();
    static JsonValue makeObject();

    JsonType type() const { return type_; }
    bool isNull() const { return type_ == JsonType::Null; }
    bool isBool() const { return type_ == JsonType::Bool; }
    bool isNumber() const { return type_ == JsonType::Number; }
    bool isIntegral() const { return isNumber() && is_integral_; }
    bool isString() const { return type_ == JsonType::String; }
    bool isArray() const { return type_ == JsonType::Array; }
    bool isObject() const { return type_ == JsonType::Object; }

    // ---------------- 取值 ----------------

    bool asBool(bool def = false) const;
    int64_t asInt(int64_t def = 0) const;
    double asDouble(double def = 0.0) const;
    std::string asString(const std::string& def = std::string()) const;

    // 无论什么类型都转成字符串（数字、布尔均可），便于容错取值
    std::string toStringValue() const;

    // ---------------- 数组 ----------------

    size_t size() const;
    bool empty() const;
    const JsonValue& at(size_t index) const;
    void push(const JsonValue& value);
    void clear();

    // ---------------- 对象 ----------------

    bool has(const std::string& key) const;
    const JsonValue& get(const std::string& key) const;
    void set(const std::string& key, const JsonValue& value);
    bool remove(const std::string& key);
    std::vector<std::string> keys() const;

    // ---------------- 路径取值 ----------------
    // 支持 "data.list.0.name" 这样的点号路径，数组用数字下标
    const JsonValue& path(const std::string& dotted_path) const;
    std::string stringAt(const std::string& dotted_path, const std::string& def = std::string()) const;
    int64_t intAt(const std::string& dotted_path, int64_t def = 0) const;
    double doubleAt(const std::string& dotted_path, double def = 0.0) const;
    bool boolAt(const std::string& dotted_path, bool def = false) const;

    // ---------------- 内部访问 ----------------

    const std::vector<JsonValue>& items() const { return array_; }
    const std::vector<std::pair<std::string, JsonValue>>& members() const { return object_; }

private:
    JsonType type_ = JsonType::Null;
    bool bool_value_ = false;
    int64_t int_value_ = 0;
    double double_value_ = 0.0;
    bool is_integral_ = false;      // 数字是否为整数
    std::string string_value_;
    std::vector<JsonValue> array_;
    std::vector<std::pair<std::string, JsonValue>> object_;
};

// 递归下降 JSON 解析器
class JsonParser {
public:
    // 解析失败时返回 false，error 若不为空则写入错误描述
    static bool parse(const std::string& text, JsonValue& out, std::string* error = nullptr);

    // org.json constructors consume one value from their input.
    static bool parsePrefix(const std::string& text, JsonValue& out);
    // Read one value at offset and advance only on success.
    static bool parseNext(const std::string& text, size_t& offset, JsonValue& out);

    // 失败时返回 Null 值
    static JsonValue parse(const std::string& text);

    // 最大嵌套深度，防止恶意 JSON 导致栈溢出
    static void setMaxDepth(int depth);
};

} // namespace tvbox
