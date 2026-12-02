#pragma once

#include "runtime/builtin_methods.h"

namespace tvbox {

// 注册 Map / HashMap / LinkedHashMap / TreeMap / Hashtable 的内置方法
void registerMapBuiltins(BuiltinRegistry& registry);

} // namespace tvbox
