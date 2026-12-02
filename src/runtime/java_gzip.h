#pragma once

#include "runtime/builtin_methods.h"

namespace tvbox {

bool createGzipOutputStream(InterpreterHost& host, const std::string& class_name, Value& out);
void registerGzipBuiltins(BuiltinRegistry& registry);

} // namespace tvbox
