#include "interpreter/value.h"
#ifdef TVBOX_TRACE_SPIDER_RECEIVERS
#include <atomic>
#endif
#include <sstream>
#include <algorithm>
#include <regex>
#include <cmath>
#include <mutex>
#include <typeinfo>

#include "utils/string_utils.h"

namespace tvbox {

// ============ Value 实现 ============









struct Value::StringData {
    explicit StringData(std::string text) : utf8(std::move(text)) {}

    const std::string utf8;
    std::once_flag decoded;
    std::u16string utf16;
};

Value Value::makeString(std::string s) {
    Value val(ValueType::STRING);
    val.string_ = std::make_shared<StringData>(std::move(s));
    return val;
}

const std::string& Value::stringValue() const {
    static const std::string empty;
    return string_ ? string_->utf8 : empty;
}

const std::u16string& Value::stringUnits(std::u16string& scratch) const {
    if (!string_) {
        scratch.clear();
        return scratch;
    }
    auto& data = *string_;
    std::call_once(data.decoded, [&] { data.utf16 = str::utf8ToUtf16(data.utf8); });
    return data.utf16;
}






float Value::asFloat() const {
    switch (type) {
        case ValueType::INT: return static_cast<float>(data.i);
        case ValueType::LONG: return static_cast<float>(data.j);
        case ValueType::FLOAT: return data.f;
        case ValueType::DOUBLE: return static_cast<float>(data.d);
        default: return 0.0f;
    }
}

double Value::asDouble() const {
    switch (type) {
        case ValueType::INT: return static_cast<double>(data.i);
        case ValueType::LONG: return static_cast<double>(data.j);
        case ValueType::FLOAT: return static_cast<double>(data.f);
        case ValueType::DOUBLE: return data.d;
        default: return 0.0;
    }
}

std::string Value::asString() const {
    if (type == ValueType::STRING) {
        return stringValue();
    }
    if (type == ValueType::OBJECT && data.ptr != nullptr) {
        auto* obj = static_cast<JavaObject*>(data.ptr);
        return obj->toString();
    }
    return toString();
}



bool Value::isNumeric() const {
    return type == ValueType::BYTE || type == ValueType::SHORT ||
           type == ValueType::INT || type == ValueType::LONG ||
           type == ValueType::FLOAT || type == ValueType::DOUBLE;
}


std::string Value::toString() const {
    std::ostringstream oss;
    switch (type) {
        case ValueType::VOID: return "void";
        case ValueType::BOOLEAN: return data.z ? "true" : "false";
        case ValueType::BYTE: oss << static_cast<int>(data.b); return oss.str();
        case ValueType::CHAR: return std::string(1, static_cast<char>(data.c));
        case ValueType::SHORT: oss << data.s; return oss.str();
        case ValueType::INT: oss << data.i; return oss.str();
        case ValueType::LONG: oss << data.j; return oss.str();
        case ValueType::FLOAT: oss << data.f; return oss.str();
        case ValueType::DOUBLE: oss << data.d; return oss.str();
        case ValueType::STRING: return stringValue();
        case ValueType::OBJECT:
            if (data.ptr == nullptr) return "null";
            return static_cast<JavaObject*>(data.ptr)->toString();
        case ValueType::ARRAY:
            if (data.ptr == nullptr) return "null";
            return "[Array]";
        default: return "unknown";
    }
}

void HeapTracer::visit(const Value& value) {
    if ((value.type == ValueType::OBJECT || value.type == ValueType::ARRAY) && value.data.ptr != nullptr) {
        visit(static_cast<const JavaObject*>(value.data.ptr));
    }
}

void JavaObject::traceObjectFields(HeapTracer& tracer) const {
    if (defining_loader != nullptr) tracer.visit(defining_loader);
    for (const auto& field : fields) {
        if (has_weak_referent && field.first == kWeakReferent) continue;
        tracer.visit(field.second);
    }
}

bool JavaObject::traceReferences(HeapTracer& tracer) const {
    traceObjectFields(tracer);
    // Subclasses that keep references elsewhere override this; an unknown subclass is unsafe.
    return typeid(*this) == typeid(JavaObject);
}

bool JavaArray::traceReferences(HeapTracer& tracer) const {
    traceObjectFields(tracer);
    for (const auto& element : elements) tracer.visit(element);
    return typeid(*this) == typeid(JavaArray);
}

bool JavaString::traceReferences(HeapTracer& tracer) const {
    traceObjectFields(tracer);
    return typeid(*this) == typeid(JavaString);
}

bool JavaStringBuilder::traceReferences(HeapTracer& tracer) const {
    traceObjectFields(tracer);
    return typeid(*this) == typeid(JavaStringBuilder);
}

bool JavaList::traceReferences(HeapTracer& tracer) const {
    traceObjectFields(tracer);
    if (backing_array != nullptr) tracer.visit(backing_array);
    for (const auto& item : items) tracer.visit(item);
    return typeid(*this) == typeid(JavaList);
}

bool JavaMap::traceReferences(HeapTracer& tracer) const {
    traceObjectFields(tracer);
    for (const auto& entry : entries) tracer.visit(entry.second);
    for (const auto& entry : object_keys_) tracer.visit(entry.second.value);
    return typeid(*this) == typeid(JavaMap);
}

// ============ JavaObject 实现 ============

#ifdef TVBOX_TRACE_SPIDER_RECEIVERS
static std::atomic<uint64_t> next_diagnostic_id{1};
#endif

JavaObject::JavaObject(const std::string& cls_name) : class_name(cls_name)
#ifdef TVBOX_TRACE_SPIDER_RECEIVERS
    , diagnostic_id(next_diagnostic_id.fetch_add(1, std::memory_order_relaxed))
#endif
{}

JavaObject::~JavaObject() = default;

void JavaObject::setField(const std::string& name, const Value& value) {
    if (name == kWeakReferent) has_weak_referent = true;
    fields[name] = value;
}

Value JavaObject::getField(const std::string& name) const {
    auto it = fields.find(name);
    return it != fields.end() ? it->second : Value::makeVoid();
}

bool JavaObject::hasField(const std::string& name) const {
    return fields.find(name) != fields.end();
}

std::string JavaObject::toString() const {
    return class_name + "@" + std::to_string(reinterpret_cast<uintptr_t>(this));
}

int32_t JavaObject::hashCode() const {
    return static_cast<int32_t>(reinterpret_cast<uintptr_t>(this));
}

bool JavaObject::equals(const JavaObject* other) const {
    return this == other;
}

// ============ JavaArray 实现 ============

JavaArray::JavaArray(ValueType elem_type, size_t size)
    : JavaObject("[" + std::string([&]() {
          switch (elem_type) {
              case ValueType::BOOLEAN: return "Z";
              case ValueType::BYTE: return "B";
              case ValueType::CHAR: return "C";
              case ValueType::SHORT: return "S";
              case ValueType::INT: return "I";
              case ValueType::LONG: return "J";
              case ValueType::FLOAT: return "F";
              case ValueType::DOUBLE: return "D";
              case ValueType::STRING: return "Ljava/lang/String;";
              case ValueType::OBJECT:
              case ValueType::ARRAY:
              case ValueType::VOID: return "Ljava/lang/Object;";
          }
          return "Ljava/lang/Object;";
      }())),
      element_type(elem_type) {
    if (element_type == ValueType::BYTE) bytes.resize(size);
    else elements.resize(size);
}

JavaArray::JavaArray(ValueType elem_type, size_t size, const std::string& name)
    : JavaObject(name), element_type(elem_type) {
    if (element_type == ValueType::BYTE) bytes.resize(size);
    else elements.resize(size);
}

JavaArray::~JavaArray() = default;

size_t JavaArray::length() const {
    return element_type == ValueType::BYTE ? bytes.size() : elements.size();
}

Value JavaArray::get(size_t index) const {
    if (index >= length()) return Value::makeVoid();
    if (element_type == ValueType::BYTE) return Value::makeInt(bytes[index]);
    return elements[index];
}

void JavaArray::set(size_t index, const Value& value) {
    if (index >= length()) return;
    if (element_type == ValueType::BYTE) bytes[index] = static_cast<int8_t>(value.asInt());
    else elements[index] = value;
}

// ============ JavaString 实现 ============

JavaString::JavaString(const std::string& str)
    : JavaObject("Ljava/lang/String;"), value(str) {}

JavaString::~JavaString() = default;

std::string JavaString::toString() const {
    return value;
}

int32_t JavaString::hashCode() const {
    int32_t hash = 0;
    for (char c : value) {
        hash = 31 * hash + c;
    }
    return hash;
}

bool JavaString::equals(const JavaObject* other) const {
    if (this == other) return true;
    auto* str = dynamic_cast<const JavaString*>(other);
    return str != nullptr && value == str->value;
}

int32_t JavaString::length() const {
    return static_cast<int32_t>(value.length());
}

char JavaString::charAt(int32_t index) const {
    if (index < 0 || index >= static_cast<int32_t>(value.length())) return '\0';
    return value[index];
}

bool JavaString::contains(const std::string& substr) const {
    return value.find(substr) != std::string::npos;
}

std::string JavaString::substring(int32_t start, int32_t end) const {
    if (start < 0) start = 0;
    if (end < 0 || end > static_cast<int32_t>(value.length())) {
        end = static_cast<int32_t>(value.length());
    }
    if (start >= end) return "";
    return value.substr(start, end - start);
}

std::string JavaString::toLowerCase() const {
    std::string result = value;
    std::transform(result.begin(), result.end(), result.begin(), ::tolower);
    return result;
}

std::string JavaString::toUpperCase() const {
    std::string result = value;
    std::transform(result.begin(), result.end(), result.begin(), ::toupper);
    return result;
}

std::string JavaString::trim() const {
    size_t start = value.find_first_not_of(" \t\n\r");
    if (start == std::string::npos) return "";
    size_t end = value.find_last_not_of(" \t\n\r");
    return value.substr(start, end - start + 1);
}

std::string JavaString::replace(const std::string& target, const std::string& replacement) const {
    std::string result = value;
    size_t pos = 0;
    while ((pos = result.find(target, pos)) != std::string::npos) {
        result.replace(pos, target.length(), replacement);
        pos += replacement.length();
    }
    return result;
}

std::vector<std::string> JavaString::split(const std::string& regex) const {
    std::vector<std::string> result;
    std::regex re(regex);
    std::sregex_token_iterator it(value.begin(), value.end(), re, -1);
    std::sregex_token_iterator end;
    while (it != end) {
        result.push_back(*it++);
    }
    return result;
}

bool JavaString::startsWith(const std::string& prefix) const {
    return value.size() >= prefix.size() && 
           value.compare(0, prefix.size(), prefix) == 0;
}

bool JavaString::endsWith(const std::string& suffix) const {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

int32_t JavaString::indexOf(const std::string& str) const {
    size_t pos = value.find(str);
    return pos == std::string::npos ? -1 : static_cast<int32_t>(pos);
}

// ============ JavaStringBuilder 实现 ============

JavaStringBuilder::JavaStringBuilder()
    : JavaObject("Ljava/lang/StringBuilder;") {}

JavaStringBuilder::JavaStringBuilder(const std::string& str)
    : JavaObject("Ljava/lang/StringBuilder;"), buffer(str) {}

JavaStringBuilder::~JavaStringBuilder() = default;

JavaStringBuilder* JavaStringBuilder::append(const std::string& str) {
    buffer += str;
    return this;
}

JavaStringBuilder* JavaStringBuilder::append(int32_t value) {
    buffer += std::to_string(value);
    return this;
}

JavaStringBuilder* JavaStringBuilder::append(int64_t value) {
    buffer += std::to_string(value);
    return this;
}

JavaStringBuilder* JavaStringBuilder::append(double value) {
    buffer += std::to_string(value);
    return this;
}

JavaStringBuilder* JavaStringBuilder::append(const JavaObject* obj) {
    if (obj == nullptr) {
        buffer += "null";
    } else {
        buffer += obj->toString();
    }
    return this;
}

std::string JavaStringBuilder::toString() const {
    return buffer;
}

int32_t JavaStringBuilder::length() const {
    return static_cast<int32_t>(buffer.length());
}

void JavaStringBuilder::setLength(int32_t len) {
    if (len < 0) len = 0;
    buffer.resize(len);
}

// ============ JavaList 实现 ============

JavaList::JavaList() : JavaObject("Ljava/util/ArrayList;"), items(owned_items_), fixed_size(false), backing_array(nullptr) {}

JavaList::JavaList(JavaArray& backing)
    : JavaObject("Ljava/util/Arrays$ArrayList;"), items(backing.elements), fixed_size(true), backing_array(&backing) {}

JavaList::~JavaList() = default;

void JavaList::add(const Value& value) {
    items.push_back(value);
}

void JavaList::add(size_t index, const Value& value) {
    if (index <= items.size()) {
        items.insert(items.begin() + index, value);
    }
}

Value JavaList::get(size_t index) const {
    if (index >= items.size()) return Value::makeVoid();
    return items[index];
}

void JavaList::set(size_t index, const Value& value) {
    if (index < items.size()) {
        items[index] = value;
    }
}

void JavaList::remove(size_t index) {
    if (index < items.size()) {
        items.erase(items.begin() + index);
    }
}

size_t JavaList::size() const {
    return items.size();
}

bool JavaList::isEmpty() const {
    return items.empty();
}

void JavaList::clear() {
    items.clear();
}

bool JavaList::contains(const Value& value) const {
    for (const auto& item : items) {
        if (item.type == value.type) {
            if (item.type == ValueType::INT && item.data.i == value.data.i) return true;
            if (item.type == ValueType::STRING && item.stringValue() == value.stringValue()) return true;
            // 可扩展其他类型比较
        }
    }
    return false;
}

// ============ JavaMap 实现 ============

JavaMap::JavaMap() : JavaObject("Ljava/util/HashMap;") {}

JavaMap::~JavaMap() = default;

void JavaMap::put(const std::string& key, const Value& value) {
    const auto [entry, inserted] = entries.insert_or_assign(key, value);
    if (inserted && insertion_ordered) insertion_order_.push_back(entry->first);
}

Value JavaMap::get(const std::string& key) const {
    auto it = entries.find(key);
    return it != entries.end() ? it->second : Value::makeVoid();
}

void JavaMap::recordAccess(const std::string& key) {
    if (!access_ordered || insertion_order_.empty() || insertion_order_.back() == key) return;
    auto item = std::find(insertion_order_.begin(), insertion_order_.end(), key);
    if (item != insertion_order_.end()) std::rotate(item, item + 1, insertion_order_.end());
}

const std::string* JavaMap::eldestKey() const {
    return insertion_order_.empty() ? nullptr : &insertion_order_.front();
}

bool JavaMap::containsKey(const std::string& key) const {
    return entries.find(key) != entries.end();
}

void JavaMap::remove(const std::string& key) {
    if (const auto found = object_keys_.find(key); found != object_keys_.end()) {
        const auto [first, last] = object_slots_.equal_range(found->second.hash);
        for (auto it = first; it != last; ++it) {
            if (it->second == key) { object_slots_.erase(it); break; }
        }
        object_keys_.erase(found);
    }
    if (entries.erase(key) && insertion_ordered) {
        insertion_order_.erase(std::find(insertion_order_.begin(), insertion_order_.end(), key));
    }
}

size_t JavaMap::size() const {
    return entries.size();
}

bool JavaMap::isEmpty() const {
    return entries.empty();
}

void JavaMap::clear() {
    entries.clear();
    object_keys_.clear();
    object_slots_.clear();
    insertion_order_.clear();
}

std::string JavaMap::addObjectKey(int32_t hash, const Value& key) {
    auto slot = "\xfe" + std::to_string(next_object_key_++);
    object_keys_.emplace(slot, ObjectKey{hash, key});
    object_slots_.emplace(hash, slot);
    return slot;
}

std::vector<std::string> JavaMap::objectKeySlots(int32_t hash) const {
    std::vector<std::string> slots;
    const auto [first, last] = object_slots_.equal_range(hash);
    for (auto it = first; it != last; ++it) slots.push_back(it->second);
    return slots;
}

Value JavaMap::objectKey(const std::string& slot) const {
    const auto found = object_keys_.find(slot);
    return found == object_keys_.end() ? Value() : found->second.value;
}

std::vector<std::string> JavaMap::keySet() const {
    if (insertion_ordered) return insertion_order_;
    std::vector<std::string> keys;
    keys.reserve(entries.size());
    for (const auto& pair : entries) {
        keys.push_back(pair.first);
    }
    if (class_name == "Ljava/util/TreeMap;") {
        std::sort(keys.begin(), keys.end(), [](const auto& left, const auto& right) {
            return str::utf8ToUtf16(left) < str::utf8ToUtf16(right);
        });
    }
    return keys;
}

} // namespace tvbox
