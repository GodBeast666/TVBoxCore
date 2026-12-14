#pragma once

#include "runtime/builtin_methods.h"

namespace tvbox {

bool createGzipStream(InterpreterHost& host, const std::string& class_name, Value& out);
void registerGzipBuiltins(BuiltinRegistry& registry);

} // namespace tvbox
