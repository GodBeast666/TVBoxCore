#pragma once

#include <string>

#include "runtime/builtin_methods.h"

namespace tvbox {

// 注册 java.lang.String / StringBuilder / StringBuffer 的内置方法
void registerStringBuiltins(BuiltinRegistry& registry);

// 把 Value 转为 Java 字符串语义的文本
// （Value 可能是 STRING 值，也可能是指向 JavaString 的对象引用）
std::string javaStringOf(const Value& value);

} // namespace tvbox
